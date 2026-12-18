# Java / Android SDK API reference

NOTE: `dev.perfetto.sdk` is the official Android Perfetto TrackEvent SDK and
will soon replace `atrace` as the default. Limits below describe
`experimental_raw_proto_events` (becoming the default wire format). For custom
non-TrackEvent data sources, Android platform services currently use
[`android.tracing.perfetto.DataSource`](https://cs.android.com/android/platform/superproject/main/+/main:frameworks/base/core/java/android/tracing/perfetto/DataSource.java)
in `frameworks/base`, which is planned to move into the Perfetto repo.

## {#variants} Packaging and jarjar variants

One Java source tree under `src/android_sdk/java/main/` builds into three
variants via jarjar rules. Kotlin code calls the same classes directly.

- Standalone and host tests (`dev.perfetto.sdk`)
  - Native library: `libperfetto_jni.so`.
  - Targets: Soong `perfetto_trace_lib` (`sdk_version: "35"`),
    `perfetto_trace_lib_java` (`host_supported: true`), GN
    `//src/android_sdk/java/main:perfetto_trace_lib`.
  - `TracingPolicy` allowlist is not enforced.
- Android framework and SystemUI (`com.android.internal.dev.perfetto.sdk`)
  - Native library: `libperfetto_framework_jni.so`.
  - Target: Soong `perfetto_trace_lib_framework_java`.
  - `TracingPolicy` allowlist is enforced for the system backend.
- Android libcore / ART (`dalvik.system.dev.perfetto.sdk`)
  - Native library: static `libperfetto_libcore_jni` (`JNI_OnLoad_Perfetto`).
  - Target: Soong `perfetto_trace_lib_libcore_java` filegroup.
  - `TracingPolicy` allowlist is enforced for the system backend.

## {#perfetto-trace} PerfettoTrace

### Registration, triggers, and UUID / flow helpers

| Method | Details |
| --- | --- |
| `register(boolean isBackendInProcess)` | Returns `boolean`. Initializes the in-process (`true`) or system (`false`) backend with a 1024 KiB shmem hint under a `std::call_once` native guard. If JNI failed to load or TracingPolicy denied system access, returns `false`. When it returns `false`, do not call Category.register, `new Session`, or activateTrigger. |
| `registerWithDebugChecks(boolean isBackendInProcess)` | Same as register, plus Java-side builder misuse checks (`IllegalStateException` / `IllegalArgumentException`) and native allocation tracking. |
| `getAttemptedSystemRegistration()` | If `register(false)` passed policy and JNI checks and started asynchronous system registration, returns `true`. |
| `activateTrigger(String triggerName, int ttlMs)` | Activates a named trigger on initialized backends. If JNI failed to load, no-op. Calls before register returns `true` abort with `SIGILL`. |
| `getFlowId()` | Returns a process-unique atomic `int` flow ID. |
| `getGlobalTrackUuid()` | Returns `0L`. |
| `getProcessTrackUuid()` | Returns the cached 64-bit process track UUID (or `0L` on failure). |
| `getThreadTrackUuid(long tid)` | Returns `getProcessTrackUuid() ^ (int) tid`. |

<!-- TODO(sashwinbalaji): add support for configuring shmem_size_hint_kb and enabling both in-process and system backends in PerfettoTrace.register(). -->

### Event builder entry points

Every entry point returns a `PerfettoTrackEventBuilder`. End each chain with
`.emit()`.

| Method | Signature |
| --- | --- |
| `begin` | `PerfettoTrackEventBuilder begin(Category category, String eventName)` |
| `end` | `PerfettoTrackEventBuilder end(Category category)` |
| `instant` | `PerfettoTrackEventBuilder instant(Category category, String eventName)` |
| `counter` (long) | `counter(Category category, long value)` / `counter(Category category, long value, @CompileTimeConstant String trackName)` |
| `counterWithDynamicName` (long) | `counterWithDynamicName(Category category, long value, String trackName)` |
| `counter` (double) | `counter(Category category, double value)` / `counter(Category category, double value, @CompileTimeConstant String trackName)` |
| `counterWithDynamicName` (double) | `counterWithDynamicName(Category category, double value, String trackName)` |
| `state` | `state(Category category, String value, @CompileTimeConstant String trackName)` (`null` or `""` clears to idle) |
| `stateWithDynamicName` | `stateWithDynamicName(Category category, String value, String trackName)` |
| `expensiveDebugCallStack` | `expensiveDebugCallStack(Category category, String eventName, StackTraceElement[] stackTrace)` |
| `expensiveDebugCallStack` (weighted) | `expensiveDebugCallStack(Category category, String eventName, StackTraceElement[] stackTrace, double callstackWeight)` |

## {#category} PerfettoTrace.Category

| Member | Details |
| --- | --- |
| `Category(String name[, List<String> tags])` | Creates a category descriptor without registering natively yet. |
| `register()` | Synchronized. Allocates and registers the native category, attaches a PerfettoNativeMemoryCleaner, and returns `this`. Calls before `PerfettoTrace.register(...)` returns `true` (or native producer init in frameworks/base) abort with `SIGILL` in FailUninitialized. |
| `unregister()` | Synchronized. Unregisters the native category and returns `this`. |
| `isEnabled()` | If registered and enabled by at least one active session, returns `true`. |
| `isRegistered()` | When currently registered, returns `true`. |
| `getName()` / `getTags()` / `getPtr()` | Accessors for category name, tags list, and native pointer. |

<!-- TODO(sashwinbalaji): add support for category description, dynamic categories, and category enable/disable callbacks on PerfettoTrace.Category. -->

## {#session} PerfettoTrace.Session

Intended for tests and self-contained captures.

| Member | Details |
| --- | --- |
| `Session(boolean isBackendInProcess, byte[] config)` | Sets up and starts a session using serialized TraceConfig bytes. If JNI failed to load, returns a no-op session. Calls before `PerfettoTrace.register(...)` returns `true` abort with `SIGILL`. |
| `close()` | Synchronized. Flushes (5000 ms timeout), stops the session, reads trace bytes, destroys the native session, and returns `byte[]`. If already closed, throws `IllegalStateException`. |

## {#builder} PerfettoTrackEventBuilder

Builder instances are pooled per thread (`ThreadLocal` depth 2). Never store a
builder across calls or call `.emit()` twice on the same instance.

### Debug arguments, counters, flows, and correlation IDs

| Method | Details |
| --- | --- |
| `emit()` | Emits the event and returns the builder to the thread-local pool. |
| `addArg(String name, long\|double\|boolean\|String val)` | Appends a DebugAnnotation. |
| `setCounter(long\|double val)` | Sets the numeric value on counter events. |
| `addFlow(long id)` | Process-scoped flow (`id ^ getProcessTrackUuid()`). `setFlow` is deprecated. |
| `addTerminatingFlow(long id)` | Process-scoped terminating flow. `setTerminatingFlow` is deprecated. |
| `setCorrelationId(long id)` / `setCorrelationId(String id)` | Sets `TrackEvent.correlation_id` or `correlation_id_str`. |

<!-- TODO(sashwinbalaji): add support for global flows, custom timestamps, uint64/pointer args, and per-event flush() on PerfettoTrackEventBuilder. -->

### Track selection

Methods without `WithDynamicName` annotate `name` with `@CompileTimeConstant`
and populate `TrackDescriptor.static_name` (field 10). `*WithDynamicName`
methods populate `TrackDescriptor.name` (field 2).

| Method | Details |
| --- | --- |
| `usingTrack(PerfettoTrack track)` | Emits slice or instant events onto an immutable nested PerfettoTrack. Do not pass a PerfettoTrack to counter events (samples are silently dropped). |
| `usingNamedTrack(long id, String name, long parentUuid)` | Named slice track under `parentUuid` (plus `WithDynamicName` overload). |
| `usingProcessNamedTrack(long id, String name)` | Process-scoped named track (plus `WithDynamicName`). |
| `usingThreadNamedTrack(long id, String name, long tid)` | Thread-scoped named track (plus `WithDynamicName`). |
| `usingCounterTrack(long parentUuid, String name)` | Counter track under `parentUuid` (plus `WithDynamicName`). |
| `usingProcessCounterTrack(String name)` | Process-scoped counter track (plus `WithDynamicName`). |
| `usingThreadCounterTrack(long tid, String name)` | Thread-scoped counter track (plus `WithDynamicName`). |
| `usingStateTrack(long parentUuid, String name)` | State track under `parentUuid` (plus `WithDynamicName`). |
| `usingProcessStateTrack(String name)` | Process-scoped state track (plus `WithDynamicName`). |

<!-- TODO(sashwinbalaji): add support for usingThreadStateTrack and custom CounterDescriptor options (unit, unit_name, unit_multiplier, is_incremental, y_axis_share_key) in PerfettoTrackEventBuilder.java. -->

### Typed protobuf fields and diagnostics

| Method | Details |
| --- | --- |
| `beginProto()` / `endProto()` | Opens and closes a proto field block on the event. |
| `beginNested(long id)` / `endNested()` | Opens and closes a nested submessage (max depth 64). |
| `addField(long id, val)` | Writes a typed field (`long`, `boolean`, `double`, `String`, or `byte[]`). Accepts plain protobuf field numbers or Android ProtoStream 64-bit IDs (masks `(int) id`). |
| `getNativeAllocationStats()` | Static. Returns the `PerfettoNativeMemoryCleaner.AllocationStats` singleton. When debug checks are enabled via `registerWithDebugChecks(...)`, counts are recorded. |

`PerfettoNativeMemoryCleaner.AllocationStats` exposes
`getAllocCountForTarget(String)`, `getFreeCountForTarget(String)` (if
untracked, both throw `IllegalArgumentException`), `reset()`, and
`reportStats()`.

## {#track} PerfettoTrack

Immutable, thread-safe handle to a single or nested named track. Store handles
in `static final` fields to avoid per-event allocations.

| Method / Constant | Details |
| --- | --- |
| `PerfettoTrack.process(name)` | Rooted under the process track (`@CompileTimeConstant` name). |
| `PerfettoTrack.thread(name)` | Rooted under the emitting thread track. |
| `PerfettoTrack.global(name)` | Rooted at global scope (`0`). |
| `child([long id,] name)` | Returns a new child track under `this`. |
| `setChildOrdering(int)` | Takes `CHILD_ORDERING_{UNKNOWN=0, LEXICOGRAPHIC=1, CHRONOLOGICAL=2, EXPLICIT=3}`. |
| `setSiblingOrderRank(int rank)` | Explicit sort order among siblings (lower sorts first under `EXPLICIT`). |
| `setSiblingMergeBehavior(int)` | Takes `SIBLING_MERGE_BEHAVIOR_{UNSPECIFIED=0, BY_TRACK_NAME=1, NONE=2, BY_SIBLING_MERGE_KEY=3}`. |
| `setSiblingMergeKey(long\|String key)` | Explicit merge key. The `long` and `String` fields are mutually exclusive, so setting one clears the other. |

## {#policy} Initialization contract and Android TracingPolicy

Both [`TracingPolicy`](https://github.com/google/perfetto/blob/main/src/android_sdk/java/main/dev/perfetto/sdk/TracingPolicy.java)
and `PerfettoNativeLibrary` are package-private internal classes. Always check
the boolean returned by `PerfettoTrace.register(...)` or
`registerWithDebugChecks(...)`:

- If JNI failed to load, native methods are unbound, so `register(...)` returns
  `false` and `Category.register()`, `new Session(...)`, and
  `activateTrigger(...)` short-circuit to no-ops.
- If JNI loaded but `TracingPolicy` denied system access, `libperfetto_c` stays
  uninitialized. Calling `Category.register()`, `new Session(...)`, or
  `activateTrigger(...)` aborts the JVM with `SIGILL` in `FailUninitialized()`.
  Skipping `Category.register()` leaves `mPtr == 0`, so event emissions safely
  return the no-op builder.

In framework and libcore variants (`isBackendInProcess = false` only):

- Built-in [`ALLOWLIST`](https://github.com/google/perfetto/blob/main/src/android_sdk/java/main/dev/perfetto/sdk/TracingPolicy.java#L47-L55):
  `system_server`, `com.android.systemui`, `com.google.android.youtube`, and
  `com.google.android.googlequicksearchbox` (`:googleapp`, `:search`,
  `:interactor`).
- System property overrides (read reflectively via `android.os.SystemProperties`):
  - `persist.debug.perfetto.sdk_enable_tracing_all_apps` (`boolean`): enables
    all processes.
  - `persist.debug.perfetto.sdk_tracing_allowlist` (`String`): comma-separated
    list of extra process names.

## {#limits} Wire format limits, string encoding, and debug checks

Details below describe `experimental_raw_proto_events` (becoming the default
Java wire format):

| Property | Behavior |
| --- | --- |
| Event names | Encoded inline (no per-thread interning). |
| Buffer sizing | 256 B initial, up to 16 KiB retained non-movable array via `VMRuntime` on the Android bootclasspath, 1 MiB max event size. |
| Max nested proto depth | 64 levels. |
| String encoding | Latin-1 fast path in Java (`<= U+00FF` as single bytes, `> U+00FF` becomes `'?'`, truncates at `'\0'`). Category and trigger names use JNI UTF-8. |
| Supported proto wire types | `varint`, `fixed64` (`double`), `length-delimited` (`string`, `bytes`, `nested`). |

With `PerfettoTrace.registerWithDebugChecks(...)`, builder misuse throws
immediately instead of silently dropping events:

- Reusing a builder after `.emit()` -> `IllegalStateException`.
- Calling `addField` / `beginNested` outside `beginProto` / `endProto` ->
  `IllegalStateException`.
- Calling `addArg` / `using*` inside `beginProto` / `endProto` ->
  `IllegalStateException`.
- Unmatched `endProto()` or `endNested()` -> `IllegalStateException`.
- Exceeding 1 MiB, nesting depth 64, or invalid protobuf field number (`<= 0`
  or `> 0x1fffffff`) -> `IllegalArgumentException`.
