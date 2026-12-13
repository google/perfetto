# Recording traces with the Java SDK (Android)

The Perfetto Java SDK (`dev.perfetto.sdk`) is the official Android Perfetto
tracing SDK. It wraps the C SDK over JNI and powers tracing across Android
platform services (ActivityManagerService, WindowManagerService, Looper, View,
and SystemUI).

It will soon replace `atrace` as the default Android platform tracing path.
Pre-encoded Java protobuf emission (`experimental_raw_proto_events`) will become
the default wire format.

NOTE: This SDK targets Android platform code (framework, SystemUI, libcore) and
standalone JNI or host-JVM tests. Kotlin calls the same classes directly. For
Play Store apps, use
[`androidx.tracing`](https://developer.android.com/jetpack/androidx/releases/tracing).
For custom non-TrackEvent data sources, Android platform code uses
[`android.tracing.perfetto.DataSource`](https://cs.android.com/android/platform/superproject/main/+/main:frameworks/base/core/java/android/tracing/perfetto/DataSource.java)
in `frameworks/base`. That class will move into the Perfetto repository.

In this tutorial, you will capture a trace and inspect it in the Perfetto UI:

![Java SDK trace in Perfetto UI showing DrawFrame, Framerate counter, RenderPipeline tracks with a flow, and RendererState](/docs/images/sdk/java-sdk-tutorial-ui.png)

## Step 1: Add the dependency and imports

The Java SDK is compiled once and jarjar-repackaged into three package variants depending on where your code runs. Pick the tab matching your build environment.

<?tabs>

TAB: Android platform (Soong)

In `frameworks/base` or SystemUI, depend on `perfetto_trace_lib_framework_java` (or use the framework bootclasspath classes directly). The package prefix is jarjar-rewritten to `com.android.internal.dev.perfetto.sdk`:

```java
import com.android.internal.dev.perfetto.sdk.PerfettoTrace;
import com.android.internal.dev.perfetto.sdk.PerfettoTrace.Category;
import com.android.internal.dev.perfetto.sdk.PerfettoTrack;
```

In `libcore`, the Soong source filegroup target is `perfetto_trace_lib_libcore_java` and the jarjar prefix is `dalvik.system.dev.perfetto.sdk`.

TAB: Standalone / Host JVM test

When you build against the Perfetto repository with `tools/run_android_sdk_host_test` or `perfetto_trace_lib`, use `dev.perfetto.sdk`:

```java
import dev.perfetto.sdk.PerfettoTrace;
import dev.perfetto.sdk.PerfettoTrace.Category;
import dev.perfetto.sdk.PerfettoTrace.Session;
import dev.perfetto.sdk.PerfettoTrack;
```

</tabs?>

NOTE: In framework and libcore builds, [`TracingPolicy`](https://github.com/google/perfetto/blob/main/src/android_sdk/java/main/dev/perfetto/sdk/TracingPolicy.java#L47-L55) restricts the system backend to core processes like `system_server` and `com.android.systemui`. To test locally in another process, override the allowlist before starting your process:
`adb shell setprop persist.debug.perfetto.sdk_enable_tracing_all_apps true`

## Step 2: Register the SDK, categories, and tracks

Register Perfetto once at process startup. Register each `Category`, and define reusable `static final PerfettoTrack` handles for nested track hierarchies.

```java
public class FrameRenderer {
  private static final Category RENDERING = new Category("rendering");

  // Reusable nested track hierarchy with explicit child ordering:
  // GPU (rank 1) renders above CPU (rank 2) regardless of event order.
  private static final PerfettoTrack RENDER_PIPELINE =
      PerfettoTrack.process("RenderPipeline")
          .setChildOrdering(PerfettoTrack.CHILD_ORDERING_EXPLICIT);
  private static final PerfettoTrack GPU_TRACK =
      RENDER_PIPELINE.child("GPU").setSiblingOrderRank(1);
  private static final PerfettoTrack CPU_TRACK =
      RENDER_PIPELINE.child("CPU").setSiblingOrderRank(2);

  public static boolean initTracing(boolean inProcess) {
    // Returns false safely if JNI natives are unavailable or TracingPolicy denies access.
    if (!PerfettoTrace.register(inProcess)) {
      return false;
    }
    RENDERING.register();
    return true;
  }
}
```

Always check the boolean returned by `PerfettoTrace.register(...)` before
calling any other registration or session API:

- If `register(...)` returns `false` (either JNI loading failed or
  `TracingPolicy` denied system backend access), skip `Category.register()`,
  `new PerfettoTrace.Session(...)`, and `PerfettoTrace.activateTrigger(...)`.
  - When `TracingPolicy` denies access while JNI is loaded, `libperfetto_c`
    stays uninitialized, so calling those methods aborts the process with
    `SIGILL` in `FailUninitialized()`.
- Skipping `RENDERING.register()` keeps `mPtr == 0`. Calls to `begin`, `end`, `instant`, `counter`, `state`, and `expensiveDebugCallStack` then return `NO_OP_BUILDER` and no-op safely.

## Step 3: Emit slices, counters, states, flows, and callstacks

Java does not have RAII destructors, so wrap slice bodies in `try` / `finally`
around `PerfettoTrace.begin(...)` and `PerfettoTrace.end(...)`. Otherwise an
exception skips `end()` and leaves an unclosed slice on that thread's stack.
Every event chain ends with `.emit()`.

```java
  private static void measureLayout(int viewCount) {
    PerfettoTrace.begin(RENDERING, "MeasureLayout")
        .addArg("view_count", viewCount)
        .emit();
    try {
      doLayoutWork();
    } finally {
      PerfettoTrace.end(RENDERING).emit();
    }
  }

  private static void submitGpuWork(int frameId, int flowId) {
    PerfettoTrace.begin(RENDERING, "SubmitGpuCommands")
        .usingTrack(GPU_TRACK)
        .addArg("frame_id", frameId)
        .addTerminatingFlow(flowId)
        .setCorrelationId(frameId)
        .emit();
    try {
      doGpuSubmit();
    } finally {
      PerfettoTrace.end(RENDERING).usingTrack(GPU_TRACK).emit();
    }
  }

  private static void allocateTexture(int frameId) {
    // Low-frequency diagnostic callstack weighted by allocated bytes.
    PerfettoTrace.expensiveDebugCallStack(
            RENDERING,
            "TextureAlloc",
            Thread.currentThread().getStackTrace(),
            4096.0 * frameId)
        .addArg("frame_id", frameId)
        .emit();
  }

  public static void drawFrame(int frameId, double fps) {
    int flowId = PerfettoTrace.getFlowId();

    PerfettoTrace.begin(RENDERING, "PrepareFrame")
        .usingTrack(CPU_TRACK)
        .addArg("frame_id", frameId)
        .addFlow(flowId)
        .setCorrelationId(frameId)
        .emit();
    try {
      measureLayout(18 + frameId * 4);
      allocateTexture(frameId);
    } finally {
      PerfettoTrace.end(RENDERING).usingTrack(CPU_TRACK).emit();
    }

    PerfettoTrace.begin(RENDERING, "DrawFrame")
        .addArg("frame_id", frameId)
        .addArg("surface", "MainSurface")
        .setCorrelationId(frameId)
        .emit();
    try {
      submitGpuWork(frameId, flowId);
      PerfettoTrace.counter(RENDERING, fps, "Framerate").emit();
    } finally {
      PerfettoTrace.end(RENDERING).emit();
    }
  }
```

Use `PerfettoTrace.state(...)` for discrete component states. Passing `null` clears the state track back to idle:

```java
double[] fpsSamples = {59.4, 60.0, 58.8};
PerfettoTrace.state(RENDERING, "WARMING_UP", "RendererState").emit();
warmUp();
PerfettoTrace.state(RENDERING, "RENDERING", "RendererState").emit();
for (int frame = 1; frame <= 3; frame++) {
  drawFrame(frame, fpsSamples[frame - 1]);
}
PerfettoTrace.state(RENDERING, null, "RendererState").emit();
```

## Step 4: Capture the trace

You can capture a trace on Android with `adb shell perfetto`. In a test or standalone JVM process, self-capture with `PerfettoTrace.Session`.

<?tabs>

TAB: On Android device (adb shell perfetto)

When your service uses `PerfettoTrace.register(/* isBackendInProcess= */ false)`, record a system trace with `track_event` enabled for `"rendering"`:

```bash
adb shell perfetto \
  -c - --txt \
  -o /data/misc/perfetto-traces/java_tutorial.pftrace << 'EOF'
buffers: {
  size_kb: 8192
}
data_sources: {
  config {
    name: "track_event"
    track_event_config {
      enabled_categories: "rendering"
    }
  }
}
duration_ms: 5000
EOF

adb pull /data/misc/perfetto-traces/java_tutorial.pftrace .
```

TAB: Self-capture in a test (PerfettoTrace.Session)

In a standalone JVM or instrumentation test, register with `isBackendInProcess = true` (or `registerWithDebugChecks(true)` to catch mismatched builder calls). Wrap the workload in a `PerfettoTrace.Session`:

```java
import java.nio.file.Files;
import java.nio.file.Path;
import perfetto.protos.DataSourceConfigOuterClass.DataSourceConfig;
import perfetto.protos.TraceConfigOuterClass.TraceConfig;
import perfetto.protos.TrackEventConfigOuterClass.TrackEventConfig;

if (!PerfettoTrace.registerWithDebugChecks(/* isBackendInProcess= */ true)) {
  return;
}
RENDERING.register();

TraceConfig config =
    TraceConfig.newBuilder()
        .addBuffers(TraceConfig.BufferConfig.newBuilder().setSizeKb(1024))
        .addDataSources(
            TraceConfig.DataSource.newBuilder()
                .setConfig(
                    DataSourceConfig.newBuilder()
                        .setName("track_event")
                        .setTrackEventConfig(
                            TrackEventConfig.newBuilder()
                                .addEnabledCategories("rendering"))))
        .build();

Session session = new Session(/* isBackendInProcess= */ true, config.toByteArray());
// ... run workload ...
byte[] traceBytes = session.close();
Files.write(Path.of("java_tutorial.pftrace"), traceBytes);
```

To run the SDK's own host-JVM test suite from a Perfetto checkout:

```bash
tools/install-build-deps --java-sdk
JAVA_HOME=/path/to/jdk tools/run_android_sdk_host_test
```

</tabs?>

## Step 5: Inspect the trace in the Perfetto UI

Drag `java_tutorial.pftrace` into [https://ui.perfetto.dev](https://ui.perfetto.dev) and expand your process group. You will see:

- `MeasureLayout`, `TextureAlloc` (instant chevron), and `DrawFrame` on the thread track.
- `Framerate` plotted as a counter track (`59.4`, `60.0`, `58.8`).
- `RenderPipeline` with `GPU` sorted above `CPU` by `setSiblingOrderRank`, and a red flow arrow from `PrepareFrame` to `SubmitGpuCommands`.
- `RendererState` showing `WARMING_UP` followed by `RENDERING`.
- Clicking a `TextureAlloc` instant event displays its captured Java stack trace in the Callstack card:

![Java SDK TextureAlloc instant event selected in the Perfetto UI showing captured Java stack frames in the Callstack panel](/docs/images/sdk/java-callstack-ui.png)

## Step 6: Query the trace with Trace Processor

Check slices, correlation IDs, counters, flows, and captured Java callstack frames with `trace_processor_shell`:

```bash
trace_processor_shell -Q "
SELECT
  t.name AS track_name,
  s.name,
  ROUND(s.dur / 1e6, 2) AS dur_ms,
  EXTRACT_ARG(s.arg_set_id, 'debug.frame_id') AS frame_id,
  EXTRACT_ARG(s.arg_set_id, 'correlation_id') AS corr_id
FROM slice s
JOIN track t ON s.track_id = t.id
ORDER BY s.ts;
" java_tutorial.pftrace
```

Example output (first two of three frames shown):

```text
track_name  name               dur_ms  frame_id  corr_id
CPU         PrepareFrame       4.35    1         tp:#1
[NULL]      MeasureLayout      3.14    [NULL]    [NULL]
[NULL]      TextureAlloc       0.00    1         [NULL]
[NULL]      DrawFrame          6.42    1         tp:#1
GPU         SubmitGpuCommands  4.12    1         tp:#1
CPU         PrepareFrame       3.28    2         tp:#2
[NULL]      MeasureLayout      3.06    [NULL]    [NULL]
[NULL]      TextureAlloc       0.00    2         [NULL]
[NULL]      DrawFrame          6.26    2         tp:#2
GPU         SubmitGpuCommands  4.13    2         tp:#2
...
```

Query the captured state transitions and Java callstack frames:

```sql
SELECT t.name AS track_name, s.value, ROUND(s.dur / 1e6, 2) AS dur_ms
FROM state s
JOIN track t ON s.track_id = t.id
WHERE s.value != ''
ORDER BY s.ts;

SELECT name, COUNT(*) AS frames
FROM stack_profile_frame
WHERE name LIKE '%FrameRenderer%'
GROUP BY name;
```

Example outputs:

```text
track_name     value       dur_ms
RendererState  WARMING_UP  6.76
RendererState  RENDERING   39.50

name                           frames
FrameRenderer.allocateTexture  1
FrameRenderer.drawFrame        1
FrameRenderer.main             1
```

## Next steps

- Compare all four Android Java tracing APIs and lab latency numbers vs `atrace` in [Android Java tracing APIs compared](/docs/instrumentation/choosing-an-sdk.md#android-java-options).
- Learn recipes for [typed proto fields](/docs/instrumentation/custom-data-sources-and-protos.md#typed-proto-fields), [counters and states](/docs/instrumentation/counters-and-states.md), and [custom tracks and flows](/docs/instrumentation/tracks-flows-and-correlation.md).
- Read [How the tracing SDKs work](/docs/instrumentation/sdk-architecture.md#java-internals) to understand zero-GC pooling and `experimental_raw_proto_events` (soon to be the default Java wire format).
- Look up every class, method, and limit in the [Java / Android SDK API reference](/docs/reference/java-sdk-api.md).
