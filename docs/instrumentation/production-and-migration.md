# Configuring, testing, shipping, and migrating SDKs

## {#configure-categories} Filter categories and tags in TraceConfig

Configure `track_event_config` inside the `track_event` data source to choose
which categories and tags record data:

```protobuf
data_sources {
  config {
    name: "track_event"
    track_event_config {
      enabled_categories: "rendering"
      enabled_categories: "net.*"
      disabled_categories: "net.debug"
      disabled_tags: "slow"
      disabled_tags: "debug"
    }
  }
}
```

WARNING: In C, Java, and Rust, unmatched categories are disabled by default. An empty `track_event_config {}` records nothing. Pass `enabled_categories: "*"` to enable all non-slow and non-debug categories. Category and tag wildcards match only the prefix before the first `*`. Characters after it are ignored (`"*net*"` acts like `"*"`, and `"a.*.b"` acts like `"a.*"`). Avoid leading or mid-string `*` patterns.

When `disabled_tags` is omitted, C, Java, and Rust default it to `["slow", "debug"]` (matching `track_event_config.proto`). See the [TrackEvent configuration and SQL schema reference](/docs/reference/track-event-config.md) for the 8-step matching order and field support.

## {#share-categories} Share categories across multiple files (C SDK)

Put your X-macro list and `PERFETTO_TE_CATEGORIES_DECLARE` in a shared header (`my_categories.h`). Then call `PERFETTO_TE_REGISTER_CATEGORIES` once at startup:

```c
// my_categories.h
#pragma once
#include "perfetto_c.h"

#define MY_APP_CATEGORIES(C)                            \
  C(rendering, "rendering", "Rendering events", "gfx")  \
  C(net, "net", "Network requests")                     \
  C(net_dbg, "net.debug", "Verbose network logs", "debug")

PERFETTO_TE_CATEGORIES_DECLARE(MY_APP_CATEGORIES)
```

Define the storage in one `.c` or `.cc` translation unit (`my_categories.c`):

```c
// my_categories.c
#include "my_categories.h"
PERFETTO_TE_CATEGORIES_DEFINE(MY_APP_CATEGORIES)
```

<!-- TODO(sashwinbalaji): add support for PERFETTO_TE_CATEGORIES_DECLARE_EXPORTED / DEFINE_EXPORTED visibility attributes and >4 tags per category in te_category_macros.h. -->

## {#guard-work} Guard expensive payloads and react to session state

When the category is disabled, arguments passed inside `PERFETTO_TE(...)` are skipped because the macro wraps emission in `?:`. If computing an argument takes multiple statements, guard it explicitly or register a category callback.

<?tabs>

TAB: C

```c
if (PERFETTO_TE_IS_CATEGORY_ENABLED(rendering)) {
  char summary[128];
  FormatRenderPassSummary(summary, sizeof(summary));
  PERFETTO_TE(rendering, PERFETTO_TE_INSTANT("RenderPass"),
              PERFETTO_TE_ARG_STRING("summary", summary));
}
```

When a session enables or disables a category, register a callback to react (for example, to turn on GPU timing queries). If a matching session is already running, the callback fires upon registration:

```c
static void OnRenderingChanged(struct PerfettoTeCategoryImpl* cat,
                               PerfettoDsInstanceIndex inst_id,
                               bool enabled,
                               bool global_state_changed,
                               void* user_arg) {
  (void)cat; (void)inst_id; (void)user_arg;
  if (global_state_changed) {
    SetGpuTimersEnabled(enabled);
  }
}

PerfettoTeCategorySetCallback(&rendering, OnRenderingChanged, NULL);
```

TAB: Java

```java
if (RENDERING.isEnabled()) {
  String summary = formatRenderPassSummary();
  PerfettoTrace.instant(RENDERING, "RenderPass")
      .addArg("summary", summary)
      .emit();
}
```

<!-- TODO(sashwinbalaji): add support for category enable/disable callbacks on PerfettoTrace.Category in dev.perfetto.sdk. -->

TAB: Rust

```rust
use perfetto_sdk::{track_event_category_enabled, track_event_set_category_callback};

if track_event_category_enabled!("rendering") {
    let summary = format_render_pass_summary();
    track_event_instant!("rendering", "RenderPass", |ctx: &mut EventContext| {
        ctx.add_debug_arg("summary", TrackEventDebugArg::String(&summary));
    });
}

track_event_set_category_callback!("rendering", |_inst_id, enabled, global_changed| {
    if global_changed {
        set_gpu_timers_enabled(enabled);
    }
});
```

</tabs?>

## {#flush-triggers} Flush buffers and activate trace triggers

### Flush thread buffers

Track events buffer in per-thread shared memory chunks before reaching the central trace buffer. Flush explicitly before a crash handler exits or before stopping a short trace:

- In C, add `PERFETTO_TE_FLUSH()` to an event, or call `PerfettoTracingSessionFlushBlocking(session, 5000)`.
- In Rust, call `ctx.set_flush()` on an event, or `session.flush_blocking(Duration::from_secs(5))`.
- In Java, `Session.close()` flushes automatically with a 5000 ms timeout before stopping.

<!-- TODO(sashwinbalaji): add support for a per-event flush() method on PerfettoTrackEventBuilder in dev.perfetto.sdk. -->

### Activate a background trace trigger

In ring-buffer ("always-on") tracing, `traced` keeps recent events in memory. When an app activates a named trigger (such as a janky frame), `traced` saves a trace:

<?tabs>

TAB: C

```c
// Notify any active session listening for "slow-frame" (valid for 5 seconds).
PerfettoProducerActivateTrigger("slow-frame", 5000);
```

TAB: Java

```java
// In Android framework services, check getAttemptedSystemRegistration() if you
// need to know whether this process initialized the system backend without
// spawning the external trigger binary.
PerfettoTrace.activateTrigger("slow-frame", 5000);
```

TAB: Rust

```rust
Producer::activate_trigger("slow-frame", Duration::from_secs(5))?;
```

</tabs?>

Matching `trigger_config` in `TraceConfig`:

```protobuf
trigger_config {
  trigger_mode: STOP_TRACING
  trigger_timeout_ms: 60000
  triggers {
    name: "slow-frame"
    stop_delay_ms: 1000
  }
}
```

## {#memory-tuning} Tune shared memory, timestamps, and buffer-exhausted policy

- When initializing the producer, set `shmem_size_hint_kb` (a multiple of 4 KiB, up to 32 MiB) to absorb high-rate bursts. Set `args.shmem_size_hint_kb = 2048` in C or `.shmem_size_hint_kb(2048)` in Rust. In Java, JNI sets a fixed 1024 KiB hint.
- To override an event timestamp, pass `PERFETTO_TE_TIMESTAMP(ts)` in C (`PerfettoTeGetTimestamp()` or custom `{clock_id, ns}`) or `ctx.set_timestamp(...)` in Rust.
- For custom data sources, set `params.buffer_exhausted_policy` on `PerfettoDsParams` (or `.buffer_exhausted_policy(...)` in Rust). Use `DROP` (default, never stalls), `STALL_AND_DROP`, or `STALL_AND_ABORT` (crashes on timeout, for tests only).

<!-- TODO(sashwinbalaji): add support for configurable shmem_size_hint_kb and custom timestamps in dev.perfetto.sdk. -->

## {#android-policy} Enable Java SDK tracing outside the Android allowlist

In Android framework (`com.android.internal.dev.perfetto.sdk`) and libcore (`dalvik.system.dev.perfetto.sdk`) builds, [`TracingPolicy`](https://github.com/google/perfetto/blob/main/src/android_sdk/java/main/dev/perfetto/sdk/TracingPolicy.java#L47-L55) limits `PerfettoTrace.register(false)` to an allowlist. That list includes `system_server`, `com.android.systemui`, and selected Google apps.

This keeps un-allowlisted app processes from opening producer sockets and starting Perfetto threads during rollout. Before starting your process on a development device, override the allowlist:

```bash
# Option 1: allow a comma-separated list of process names
adb shell setprop persist.debug.perfetto.sdk_tracing_allowlist "com.example.myapp,com.example.service"

# Option 2: allow all processes on the device
adb shell setprop persist.debug.perfetto.sdk_enable_tracing_all_apps true
```

In standalone / host-JVM builds (`dev.perfetto.sdk`) and for in-process
sessions (`isBackendInProcess = true`), `TracingPolicy` allows registration
unconditionally.

JNI registration is non-fatal. If native libraries fail to load (under Ravenwood or stripped host environments), `PerfettoTrace.register(...)` returns `false` and SDK calls no-op safely.

WARNING: If `TracingPolicy` denies registration in framework or libcore builds, JNI is loaded while `libperfetto_c` stays uninitialized. Because `frameworks/base` can also initialize the producer natively via `Trace.nativeRegisterWithPerfetto()`, `Category.register()` has no Java guard. When `PerfettoTrace.register(...)` returns `false`, skip `Category.register()`, `new Session(...)`, and `activateTrigger(...)`. Otherwise the process will abort with `SIGILL`. Leaving categories unregistered makes event calls no-op safely.

## {#unit-testing} Write automated trace tests

Use the in-process backend so tests capture real trace bytes without a `traced` daemon.

<?tabs>

TAB: C

Initialize `PERFETTO_BACKEND_IN_PROCESS` and start a `PerfettoTracingSessionImpl`. Run your code, call `PerfettoTracingSessionStopBlocking`, and read trace bytes with `PerfettoTracingSessionReadTraceBlocking`. You can then inspect packets or query them with `trace_processor_shell`.

TAB: Java

Use `PerfettoTrace.registerWithDebugChecks(true)` to fail with `IllegalStateException` on mismatched `beginProto`/`endProto` or reused builders. Check `PerfettoTrackEventBuilder.getNativeAllocationStats()` to make sure that native allocations stay bounded:

```java
if (!PerfettoTrace.registerWithDebugChecks(/* isBackendInProcess= */ true)) {
  return;
}
RENDERING.register();

Session session = new Session(/* isBackendInProcess= */ true, configBytes);
drawFrame(1, 60.0);
byte[] traceBytes = session.close();

// Parse traceBytes with Trace.parseFrom(traceBytes) or pass to trace_processor_shell.
var stats = PerfettoTrackEventBuilder.getNativeAllocationStats();
```

TAB: Rust

Initialize `Backends::IN_PROCESS`, open `TracingSession::in_process()?`, and run your code. Then decode packets with `PbDecoder` (see [/contrib/rust-sdk/perfetto/src/tracing_session.rs](/contrib/rust-sdk/perfetto/src/tracing_session.rs)).

</tabs?>

## {#migrate-atrace} Migrate incrementally from ATrace without duplicate slices

When an Android component moves from ATrace (`android.os.Trace` or `ATRACE_BEGIN`) to the Perfetto C or Java SDK, deployed configurations differ. Older trace configurations still request ATrace categories, while newer ones request `track_event`.

To roll out without breaking older configurations or emitting duplicate slices:

1. In configurations that collect both `linux.ftrace` and `track_event`, list migrated categories in `atrace_categories_prefer_sdk` alongside `atrace_categories` inside `ftrace_config`.
2. `traced_probes` still enables all requested `atrace_categories` via `atrace` so unmigrated processes keep emitting ATrace events. If every active session requesting a category also lists it in `atrace_categories_prefer_sdk`, `FtraceConfigMuxer` runs `atrace --prefer_sdk <categories>`. Dual-instrumented processes then suppress legacy ATrace writes and emit via `track_event`.
3. If any concurrent active session omits that category from `atrace_categories_prefer_sdk`, `FtraceConfigMuxer` drops it from `--prefer_sdk`. Dual-instrumented processes then fall back to ATrace so that session still receives events.

```protobuf
data_sources {
  config {
    name: "linux.ftrace"
    ftrace_config {
      atrace_categories: "gfx"
      atrace_categories_prefer_sdk: "gfx"
    }
  }
}
data_sources {
  config {
    name: "track_event"
    track_event_config {
      enabled_categories: "gfx"
    }
  }
}
```

## {#migrate-cpp} Migrate from the C++ SDK to the C SDK

Both SDKs write the same `track_event` protobuf wire format, so you can migrate
one component at a time:

1. Replace `perfetto.h` / `perfetto.cc` with `perfetto_c.h` / `perfetto_c.cc`
   (or link `libperfetto_c`).
2. Update `TrackEventConfig` files to list `enabled_categories` explicitly (the C SDK disables unmatched categories by default).
3. Replace `PERFETTO_DEFINE_CATEGORIES` with an X-macro list and `PERFETTO_TE_CATEGORIES_DEFINE`.
4. Map `TRACE_EVENT` and `TRACE_COUNTER` calls using [Migrating from the C++ SDK to the C SDK](/docs/instrumentation/cpp-sdk-migration-and-legacy.md).
5. Check emitted slices, counters, and flows in `trace_processor_shell`.

## {#packaging} Package and link the C and Rust SDKs

### C SDK: static amalgamation vs shared library

- Static amalgamation (default) compiles `perfetto_c.cc` directly into your binary or static library. On Windows, compile caller files as C++17.
- Shared library builds (`libperfetto_c.so`, `.dylib`, or `.dll`) need two macros. Full C ABI stability is targeted for the end of 27Q1:
  - When compiling objects that build `libperfetto_c`, define `PERFETTO_SDK_SHLIB_IMPLEMENTATION`. When `PERFETTO_SDK_SHLIB` is defined, amalgamated `perfetto_c.cc` sets this macro automatically.
  - When compiling callers that link dynamically, define `PERFETTO_SDK_SHLIB`. On Windows, this expands `PERFETTO_SDK_EXPORT` to `dllimport`.
- For multi-machine trace merging, call `PerfettoProducerBackendInitArgsSetMachineId(backend_args, machine_id)` before `PerfettoProducerInProcessInit(backend_args)` and set `trace_all_machines: true` in `TraceConfig`.

### Optional codecs (`perfetto_sdk_config.h`)

The amalgamated C and C++ SDKs keep optional compression and regex libraries off
by default. Opt in by placing `perfetto_sdk_config.h` on your include path
(`build_config.h` detects it via `__has_include`):

```c
// perfetto_sdk_config.h
#define PERFETTO_SDK_ENABLE_ZLIB 1  // optional
#define PERFETTO_SDK_ENABLE_ZSTD 1  // optional
#define PERFETTO_SDK_ENABLE_RE2  1  // optional
```

| Macro | Link | System header | Effect |
| --- | --- | --- | --- |
| `PERFETTO_SDK_ENABLE_ZLIB` | `-lz` | `zlib.h` | Deflate compression on the in-process backend (`TraceConfig.compression { deflate {} }`) |
| `PERFETTO_SDK_ENABLE_ZSTD` | `-lzstd` | `zstd.h` | Zstd compression on the in-process backend (`TraceConfig.compression { zstd { level: N } }`) |
| `PERFETTO_SDK_ENABLE_RE2` | `-lre2` | `re2/re2.h` | Replaces `std::regex` in `base::Regex` with RE2 for faster configuration matching |

On Debian/Ubuntu install `zlib1g-dev`, `libzstd-dev`, or `libre2-dev`. On
Fedora install `zlib-devel`, `libzstd-devel`, or `re2-devel`.

<!-- TODO(sashwinbalaji): add support for machine_id directly on struct PerfettoProducerInitArgs in producer.h and compile-time strip macro PERFETTO_TE_DISABLE in te_macros.h. -->

### Rust SDK: Cargo features

- `vendored` (enabled by default) compiles and statically links bundled `perfetto_c`.
- `intrinsics` (optional, nightly Rust) enables `likely()` / `unlikely()` branch prediction hints on the disabled fast path.
- External `libperfetto_c` uses `default-features = false` with `PERFETTO_SYS_LIB_DIR` and `PERFETTO_SYS_INCLUDE_DIR`.

## See also

- [TrackEvent configuration and SQL schema reference](/docs/reference/track-event-config.md)
- [Migrating from the C++ SDK to the C SDK](/docs/instrumentation/cpp-sdk-migration-and-legacy.md)
- [How the tracing SDKs work](/docs/instrumentation/sdk-architecture.md)
