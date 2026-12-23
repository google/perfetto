# Choosing a tracing SDK

Perfetto ships one shared C tracing library (`libperfetto_c`) with language
bindings on top. It also keeps the older standalone C++ Client Library
(`perfetto.h` and `perfetto.cc`). All track-event SDKs write the same
`perfetto.protos.TrackEvent` wire format. Events from C, C++, Java, and Rust merge
on one timeline in [ui.perfetto.dev](https://ui.perfetto.dev) and Trace
Processor.

## {#why-c-over-cpp} Why new C and C++ projects should use the C SDK

For new C or C++ code, start with the C SDK (`perfetto_c.h` and `perfetto_c.cc`,
or `libperfetto_c`).

- New SDK features and optimizations land in the C SDK. The C++ SDK is in
  maintenance mode with no new features planned.
- The C SDK hides its runtime behind a C ABI in `include/perfetto/public/abi/`:
  - The C++ SDK exposes templates and STL types in its headers, so every binary
    had to link Perfetto statically.
  - With `libperfetto_c`, native modules can share one library without C++ STL
    or compiler ABI mismatches. Full C ABI stability is targeted for the end of
    27Q1.
- `te_macros.h` and `track_event.h` support newer TrackEvent primitives directly.
  These include state tracks (`PERFETTO_TE_STATE`), typed track registration
  structs, inline track ordering and merging, named-scope flows,
  `correlation_id`, and `PERFETTO_TE_NO_INTERN`.
- Call sites are smaller and builds are faster:
  - C++ `TRACE_EVENT` macros instantiate variadic templates at every call site.
  - `PERFETTO_TE` builds a flat stack array of small structs and calls one
    out-of-line entry point (`PerfettoTeHlEmitImpl`).
- Mixed C and C++ codebases share one header (`perfetto_c.h`) and can register
  or unregister categories at runtime (the C++ SDK uses a fixed compile-time
  list):
  - C++17 files still get RAII scoped slices via `PERFETTO_TE_SCOPED`.
  - Both the Android Java SDK and Rust SDK wrap this same C ABI.

## {#when-cpp} When the C++ SDK still fits

If your codebase already depends on the C++ SDK (`include/perfetto/tracing/`, or
`perfetto.h` and `perfetto.cc`), or needs an unported feature, keep using it.

- Existing C++ SDK or Chromium projects can stay on it or migrate one module at
  a time using
  [Migrating from the C++ SDK to the C SDK](/docs/instrumentation/cpp-sdk-migration-and-legacy.md).
- `TrackEventConfig.filter_debug_annotations` and `filter_dynamic_event_names`
  work in the C++ SDK today and are ignored by C, Java, and Rust. C SDK parity
  is planned over the next few months.
- Structured `TracedValue` args, multi-category events (`"cat1,cat2"`), and
  `enable_thread_time_sampling` are currently C++ SDK only. Structured args and
  multi-category events are coming to the C SDK soon.
- `TracingSession::Setup(cfg, fd)` streams long in-process recordings directly
  to a file descriptor instead of buffering in RAM.
- MSVC lacks C11 `<stdatomic.h>` for pure `.c` compilation of the C SDK.
  Compiling C SDK callers as C++17 works on Windows.

## {#android-java-options} Android Java tracing APIs compared

Android exposes four Java tracing APIs across different layers of the stack:

1. [`dev.perfetto.sdk`](https://github.com/google/perfetto/tree/main/src/android_sdk)
   (Perfetto Java SDK)
   - Official Perfetto SDK for Android platform Java and Kotlin code, built on
     `libperfetto_c` over JNI.
   - Supports custom categories, typed args, counters, state tracks, nested
     tracks with ordering and merging, flows, correlation IDs, callstacks, and
     typed proto fields with zero steady-state heap allocation.
   - Jarjar-repackaged in AOSP as `com.android.internal.dev.perfetto.sdk`
     (framework, SystemUI) and `dalvik.system.dev.perfetto.sdk` (libcore).
   - `experimental_raw_proto_events` is becoming the default Java wire format,
     and the Perfetto SDK will soon replace `atrace` as the default Android
     platform tracing path.
2. [`android.os.Trace`](/docs/getting-started/atrace.md) (ATrace)
   - Legacy Android API. Every event formats text and issues a kernel `write()`
     syscall into ftrace (`trace_marker`), and all events contend on one global
     ftrace ring buffer.
   - Supports only basic slices, platform instants, and integer counters.
   - Android platform components are migrating from `atrace` to the Perfetto SDK.
3. [`androidx.tracing`](https://developer.android.com/jetpack/androidx/releases/tracing)
   (Jetpack)
   - Public Jetpack library for Play Store apps, with Kotlin coroutine helpers
     and API-level compatibility. Use this for Play Store apps instead of
     bundling `dev.perfetto.sdk`.
4. [`android.tracing.perfetto.DataSource`](https://cs.android.com/android/platform/superproject/main/+/main:frameworks/base/core/java/android/tracing/perfetto/DataSource.java)
   - Java-only API in Android `frameworks/base` (built on `libperfetto_c`) for
     custom non-TrackEvent `TracePacket` dumps like SurfaceFlinger or
     WindowManager.
   - Planned to move into the Perfetto GitHub repository alongside
     `dev.perfetto.sdk`.

### Calling-thread performance: `atrace` vs Perfetto Java SDK

The Perfetto Java SDK numbers below use `experimental_raw_proto_events`, which
is becoming the default Java wire format. Android `TracePerfTest` lab runs tested
Pixel 8, Pixel 9 Pro XL, and Pixel 10 Pro (median of 5 runs per arm). The
Perfetto Java SDK cuts calling-thread latency by 67% to 75% compared to
`android.os.Trace`.

![Android TracePerfTest calling-thread latency comparing atrace and Perfetto Java SDK (experimental_raw_proto_events) on Pixel 8, Pixel 9 Pro XL, and Pixel 10 Pro](/docs/images/sdk/java-sdk-vs-atrace-perf.png)

Googlers can inspect the full lab comparison at
[go/perfetto-java-sdk-atrace-perf](http://go/perfetto-java-sdk-atrace-perf) and
ongoing `TracePerfTest` runs at
[go/perfetto-java-sdk-perf-dash](http://go/perfetto-java-sdk-perf-dash).

## {#rust-positioning} The Rust SDK

The Rust SDK under `/contrib/rust-sdk/` (crates.io:
[`perfetto-sdk`](https://crates.io/crates/perfetto-sdk), `perfetto-sdk-derive`,
`tracing-perfetto-sdk`, and `perfetto-sdk-protos-gpu`) is community-maintained
by [David Reveman](https://github.com/dreveman) and other Meta engineers.

It wraps `libperfetto_c` with safe builders, drop-based `scoped_track_event!`,
automatic function tracing (`#[tracefn]`), custom `DataSource` support, and a
`tracing-subscriber` layer. It emits the same wire format as the C SDK.

## {#parity-diffs} Current parity differences across SDKs

Because Java and Rust wrap the C SDK, most TrackEvent features behave the same
across languages. A few gaps remain and are planned to be closed soon.

### C, Java, and Rust vs C++ SDK

- Unmatched categories are disabled by default in C, Java, and Rust, whereas
  the C++ SDK enables them by default.
- `filter_debug_annotations`, `filter_dynamic_event_names`, structured
  `TracedValue` args, multi-category events, `enable_thread_time_sampling`, and
  `Setup(cfg, fd)` file streaming are currently C++ SDK only. Privacy
  filtering, structured args, and multi-category events are coming to the C SDK
  soon.

### Java SDK (`dev.perfetto.sdk`) vs C SDK

- Counter tracks use default descriptors today (no custom units, multipliers,
  incremental deltas, or shared Y-axis keys yet).
- Flows are process-scoped only (no cross-process global flows yet).
- Debug args cover `long`, `double`, `boolean`, and `String` (no separate
  `uint64` or pointer types).
- Standalone custom data sources currently live in Android's
  `android.tracing.perfetto.DataSource` until migrated into the Perfetto repo.

### Rust SDK (`perfetto-sdk`) vs C SDK

- State tracks (`PERFETTO_TE_TYPE_STATE`), `EventContext` helpers for
  correlation IDs, named-scope flows, and structured `CounterTrackParams` are
  not yet wrapped in high-level macros. Proto-field workarounds exist for
  correlation IDs and counter descriptors.

<!-- TODO(sashwinbalaji): update parity differences section as C, Java, and Rust close remaining gaps. -->

## Next steps

- Start with [Recording traces with the C SDK](/docs/getting-started/c-sdk.md),
  [Recording traces with the Java SDK](/docs/getting-started/java-sdk.md), or
  [Recording traces with the Rust SDK](/docs/getting-started/rust-sdk.md).
- Read [How the tracing SDKs work](/docs/instrumentation/sdk-architecture.md)
  for tracing v2, TraceBufferV3, C ABI layering, and Java SDK internals.
- Check [Migrating from the C++ SDK to the C SDK](/docs/instrumentation/cpp-sdk-migration-and-legacy.md)
  if you maintain existing C++ SDK instrumentation.
