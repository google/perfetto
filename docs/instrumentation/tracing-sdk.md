# Tracing SDK

Perfetto ships a C tracing library (libperfetto_c) with language bindings on top
of it. For new native C and C++ code, use the C SDK. It hides its runtime behind a C
ABI (stability targeted for the end of 27Q1). It also builds faster with smaller
call sites and supports newer TrackEvent primitives like inline nested track
ordering and correlation IDs. The older C++ SDK is in maintenance mode with no
new features planned.

## {#pick-sdk} Which SDK should you use?

```mermaid
flowchart TD
    Start["What are you instrumenting?"] --> Native["C or C++ code"]
    Start --> Android["Android Java or Kotlin"]
    Start --> Rust["Rust code"]
    Native --> Existing{"Already using the C++ SDK?"}
    Existing -- "No (new code)" --> CSDK["C SDK (Recommended)"]
    Existing -- "Yes" --> CppChoice["Keep C++ SDK or migrate to C SDK"]
    Android --> Platform{"Android platform / framework / JNI?"}
    Platform -- "Yes, timeline TrackEvents" --> JavaSDK["Java SDK (dev.perfetto.sdk)"]
    Platform -- "Yes, custom non-TrackEvent proto" --> AndroidDS["android.tracing.perfetto.DataSource"]
    Platform -- "No (Play Store app)" --> ATrace["androidx.tracing or android.os.Trace"]
    Rust --> RustSDK["Rust SDK (perfetto-sdk)"]
```

| SDK | Use case and support | Start here |
| --- | --- | --- |
| [C SDK](https://github.com/google/perfetto/releases/latest) | C11 and C++17. New native apps, Android native services, and shared libraries. Official, active development (ABI stability targeted for end of 27Q1). | [Recording traces with the C SDK](/docs/getting-started/c-sdk.md) |
| [Java SDK](https://github.com/google/perfetto/tree/main/src/android_sdk) | Java and Kotlin (`dev.perfetto.sdk`). Android platform services, SystemUI, libcore, and JNI host tests. Official Android tracing SDK built on the C SDK (soon the default as `atrace` migrates to it). | [Recording traces with the Java SDK](/docs/getting-started/java-sdk.md) |
| [Android DataSource](https://cs.android.com/android/platform/superproject/main/+/main:frameworks/base/core/java/android/tracing/perfetto/DataSource.java) | Java (`android.tracing.perfetto.DataSource`). Standalone custom protobuf data sources in Android platform services (such as WindowManager or SurfaceFlinger dumps). Official Android platform API built on the C SDK, currently in `frameworks/base`. | [Custom Java data sources](/docs/instrumentation/custom-data-sources-and-protos.md#android-java-ds) |
| [Rust SDK](https://crates.io/crates/perfetto-sdk) | Rust edition 2024 (`perfetto-sdk`). Rust applications, `tracing` crate users, and GPU tooling. Community-maintained by [David Reveman](https://github.com/dreveman) and other Meta engineers on top of the C SDK. | [Recording traces with the Rust SDK](/docs/getting-started/rust-sdk.md) |
| [C++ SDK](https://github.com/google/perfetto/releases/latest) | C++17. Existing Chromium and C++ SDK codebases. Official, maintenance mode with no new features planned. | [C++ SDK quickstart](/docs/getting-started/in-app-tracing.md) |
| [`androidx.tracing`](https://developer.android.com/jetpack/androidx/releases/tracing) / [`android.os.Trace`](/docs/getting-started/atrace.md) | Java, Kotlin, C/C++. Public Play Store apps and legacy Android slices. Stable Android / Jetpack API (`atrace` is slow and migrating to the Perfetto SDK). | [Instrumenting with atrace](/docs/getting-started/atrace.md) |

NOTE: `android.tracing.perfetto.DataSource` is currently a Java-only custom data source API inside Android's `frameworks/base` repository. We plan to migrate it into the GitHub Perfetto repository alongside `dev.perfetto.sdk` so Java projects outside the Android platform can use it too.

<!-- TODO(sashwinbalaji): migrate android.tracing.perfetto.DataSource from Android frameworks/base into the GitHub Perfetto repository for wider use. -->

Read [Choosing a tracing SDK](/docs/instrumentation/choosing-an-sdk.md) for a full comparison of tradeoffs, `atrace` vs Perfetto SDK benchmark numbers, and migration guidance.

## {#in-process-vs-system-mode} In-process vs system mode

Before picking a tutorial, decide whether you want to capture traces inside your own process or merge your app's events into a system-wide trace. Both modes write the exact same `.pftrace` format and can be enabled together.

### {#in-process-mode} In-process mode

In-process mode runs the tracing service on an internal thread inside your application. Your app owns both the producer and consumer sides, so it can start, stop, and read traces without a background daemon or OS privileges.

### {#system-mode} System mode

System mode connects your application to the OS-wide `traced` daemon over IPC. That lets Perfetto merge your app's slices onto the same timeline as kernel CPU scheduling (`ftrace`), memory counters, and events from other processes.

### {#recording} Recording traces through the API

In in-process mode, your code controls the session lifecycle directly through the
SDK (`PerfettoTracingSession*` in C, `PerfettoTrace.Session` in Java, or
`TracingSession` in Rust). Your process then reads back the `.pftrace` bytes. In
system mode, an external consumer such as `perfetto`, `tracebox`, or
`adb shell perfetto` starts and stops the session. That keeps unprivileged
producers from reading data from other processes.

Follow the language tutorials below for complete in-process recording examples, or jump to [Recording app and system traces with the C SDK](/docs/getting-started/c-sdk-system-tracing.md) for system mode. See [How the tracing SDKs work](/docs/instrumentation/sdk-architecture.md#producers-and-backends) for the producer and shared memory architecture.

## {#start-here} Tutorials

Each tutorial walks through instrumenting a small program, recording a trace, opening it in the Perfetto UI, and querying it with PerfettoSQL.

- [Recording traces with the C SDK](/docs/getting-started/c-sdk.md) walks through downloading the 2-file amalgamated C SDK, recording slices, counters, states, and flows in-process, and inspecting the trace.
- [Recording traces with the Java SDK (Android)](/docs/getting-started/java-sdk.md) instruments Android platform or host-JVM code with `dev.perfetto.sdk`, captures traces, and queries the results.
- [Recording traces with the Rust SDK](/docs/getting-started/rust-sdk.md) shows how to add `perfetto-sdk`, `#[tracefn]`, and `tracing-perfetto-sdk` to a Rust binary and inspect the resulting trace.
- [Recording app and system traces with the C SDK](/docs/getting-started/c-sdk-system-tracing.md) switches to the system backend so app slices sit alongside OS counters and CPU scheduling.
- [C++ SDK quickstart](/docs/getting-started/in-app-tracing.md) is the legacy quickstart for existing projects on the C++ Client API (`perfetto.h` and `perfetto.cc`).

## {#how-to} Instrumentation how-to guides

Each guide shows working C, Java, Rust, and C++ recipes alongside Perfetto UI visuals and Trace Processor SQL queries.

- [Slices, instants, annotations, and callstacks](/docs/instrumentation/slices-and-annotations.md) covers timed spans, instant markers, debug arguments, dynamic strings, source locations, and inline callstacks.
- [Counters and state tracks](/docs/instrumentation/counters-and-states.md) covers integer and floating-point counters, units, shared Y-axes, and named state tracks.
- [Custom tracks, flows, and correlation IDs](/docs/instrumentation/tracks-flows-and-correlation.md) covers async cross-thread slices, nested track trees, track ordering and sibling merging, causal flows, and correlation IDs.
- [Typed protos and custom data sources](/docs/instrumentation/custom-data-sources-and-protos.md) covers typed protobuf fields on `TrackEvent`, the low-level TrackEvent API, and custom data sources. It covers `PerfettoDs`, Android `android.tracing.perfetto.DataSource`, Rust `DataSource`, C++ `perfetto::DataSource`, and reporting multiple similar entities.
- [Extending TrackEvent with custom protos](/docs/instrumentation/extensions.md) explains how to define out-of-tree protobuf extensions and load their descriptors into Trace Processor.
- [Configuring, testing, shipping, and migrating](/docs/instrumentation/production-and-migration.md) covers category filtering, guards and callbacks, triggers, shared memory tuning, automated trace tests, ATrace dual-write migration, and packaging.

## {#understand} Concepts and architecture

- [Choosing a tracing SDK](/docs/instrumentation/choosing-an-sdk.md) compares the C, C++, Java, and Rust SDKs, includes `atrace` vs Perfetto SDK benchmarks, and explains how to pick one.
- [How the tracing SDKs work](/docs/instrumentation/sdk-architecture.md) explains shared memory buffers, tracing v2, TraceBufferV3, disabled fast paths, C ABI layers, track UUIDs, and Java internals.
- [API and ABI surfaces and stability](/docs/design-docs/api-and-abi.md) documents what is binary-stable in the tracing protocol and the C SDK ABI roadmap.

## {#reference} API and configuration reference

- [C SDK API and macro reference](/docs/reference/c-sdk-api.md)
- [Java / Android SDK API reference](/docs/reference/java-sdk-api.md)
- [Rust SDK API reference](/docs/reference/rust-sdk-api.md)
- [TrackEvent config and SQL schema reference](/docs/reference/track-event-config.md)
- [Migrating from the C++ SDK to the C SDK](/docs/instrumentation/cpp-sdk-migration-and-legacy.md)
- [C++ TrackEvent guide](/docs/instrumentation/track-events.md) (maintenance mode)

<a name="reporting-many-similar-things" id="reporting-many-similar-things"></a>

NOTE: Hit a C++ `DataSource::Register()` warning about reporting multiple
similar data sources (such as one counter stream per GPU)? In the C++ SDK, a
data source is keyed by its C++ class type instead of its descriptor name.
Registering the same class twice drops the second one. Register one data
source and distinguish entities with tracks or an ID field, or use separate
`struct PerfettoDs` globals in the C SDK. See
[Reporting many similar entities](/docs/instrumentation/custom-data-sources-and-protos.md#reporting-many-similar-things).
