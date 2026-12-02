---
title: Finding and fixing Android memory leaks with Perfetto, SQL, and AI agents
author: @shaibarack
summary: From interactive dominator flamegraphs and warehouse-scale BigTrace queries to AI coding agents that trace a retained heap object straight to the buggy line of Kotlin and write the regression test.
cover: cover.png
---

I work on Android system health at Google, which means my team spends a lot of time staring at heap dumps from apps that shouldn't be holding 200 MB of dead UI. Most of those bugs aren't exotic: an unregistered callback pins a destroyed `Fragment`, a window listener outlives its child `View`, or a coroutine teardown gets cancelled before `unbind()` runs.

Historically, catching those leaks in the wild meant pulling giant `.hprof` files off debuggable builds and poking around in a GUI one dump at a time. Over the past few years, the [Perfetto](https://perfetto.dev) team and ours have built out a stack that covers the full loop: capturing lightweight heap graphs on production builds, exploring dominator trees in the browser, querying them with SQL (locally in CI or across thousands of traces with BigTrace), and handing the trace straight to an AI coding agent alongside your repo.

Here's how each piece works in practice, starting with the leak patterns we run into most often.

## What makes Perfetto different as a heap analyzer

If you've debugged Java memory leaks before, you've probably used standard JVM `.hprof` snapshots. Traditional HPROF dumps serialize every primitive field and byte array payload in the process, producing huge files that are slow to transfer and disconnected from what the rest of the OS was doing when memory spiked. (If you want a refresher on how Android and the Linux kernel account for virtual memory areas, anonymous pages, RSS, PSS, and swap, see the [Debugging memory usage on Android case study](https://perfetto.dev/docs/case-studies/memory).)

Perfetto handles heap dumps differently in three ways:

First, [`android.java_hprof`](https://perfetto.dev/docs/data-sources/java-heap-profiler) records a lightweight reference graph instead of raw primitive payloads. You get every live Java/Kotlin object, its class, its shallow size, its native allocation size (via `libcore.util.NativeAllocationRegistry`), and the exact member fields connecting owners to referents. Because no string payloads or pixel buffers leave the process, it's fast, privacy-safe, and works on non-debuggable builds. (When you do need full primitive or bitmap pixel contents on a debuggable build, Perfetto also imports standard ART `.hprof` files.)

Second, a heap snapshot is just one data source in a Perfetto trace. Pairing it with [Memory Counters](https://perfetto.dev/docs/data-sources/memory-counters) lets you line up object retention right next to kernel memory counters (`anon_rss`, `swap`, `oom_score_adj`), CPU scheduling slices, GC pauses, and app lifecycle events on the same timeline.

Third, Java and native memory live under one roof. Android memory pressure crosses the JNI boundary constantly: a 64-byte Kotlin wrapper can pin a 24 MB native hardware buffer. Perfetto lets you inspect ART object retention graphs alongside [`heapprofd`](https://perfetto.dev/docs/data-sources/native-heap-profiler) native C/C++ callstack allocations and [ART allocation profiles](https://perfetto.dev/docs/getting-started/memory-profiling) in one tool.

## Anatomy of real-world Android memory leaks

Before opening a trace, it helps to know what production Android leaks actually look like. Across hundreds of investigations, the same handful of patterns keep showing up.

### Lifecycle mismatch in callback registries

Short-lived UI components often register callbacks on longer-lived registries without binding the registration to their own lifecycle.

```kotlin
// LEAK: Registered on the Activity's registry without passing a LifecycleOwner.
// The Activity outlives the Fragment and retains the callback (and Fragment) indefinitely.
class PhotoAttachmentLauncher(private val fragment: Fragment) {
  private lateinit var launcher: ActivityResultLauncher<String>

  fun init() {
    launcher = fragment.requireActivity().activityResultRegistry.register(
      "pick_photo", ActivityResultContracts.GetContent(), ::onPhotoPicked
    )
  }
}
```

In Kotlin and Java, method references (`::onPhotoPicked`) and lambdas implicitly capture their enclosing `this` reference (`PhotoAttachmentLauncher`), which holds a strong reference to the destroyed `Fragment` and its view hierarchy.

```kotlin
// FIX: Use the Fragment's lifecycle-aware registration API so the callback
// is automatically unregistered when the Fragment is destroyed.
class PhotoAttachmentLauncher(private val fragment: Fragment) {
  private val launcher = fragment.registerForActivityResult(
    ActivityResultContracts.GetContent(), ::onPhotoPicked
  )
}
```

*Inspired by a real bug in Google Messages that we found with Perfetto.*

### Window-root vs. local view scope mismatches

A subtler variation happens when helper functions attach listeners to window-level roots, like `activity.window.decorView` or a window-shared `ViewTreeObserver`, to update a short-lived child view or `Fragment`.

```kotlin
// LEAK: decorView lives as long as the Activity, retaining the listener lambda
// which captures 'this' (a short-lived RecyclerView inside a Fragment).
fun View.applyNavigationBarPadding(decorView: View) {
  ViewCompat.setOnApplyWindowInsetsListener(decorView) { _, insets ->
    updatePadding(bottom = insets.getInsets(WindowInsetsCompat.Type.navigationBars()).bottom)
    insets
  }
}
```

Attaching the listener directly to the target `View` (or removing window-level observers inside `view.doOnDetach { ... }`) keeps the callback's lifetime tied to the view it updates:

```kotlin
// FIX: Scope the insets listener directly to the target view.
fun View.applyNavigationBarPaddingSafe() {
  ViewCompat.setOnApplyWindowInsetsListener(this) { _, insets ->
    updatePadding(bottom = insets.getInsets(WindowInsetsCompat.Type.navigationBars()).bottom)
    insets
  }
}
```

*Based on a real leak in YouTube.*

### Unbounded asset retention in long-lived listeners

When a component registers itself with a long-lived service or singleton cache and hangs onto decoded `Bitmap` instances without an eviction cap or teardown hook, a small reference leak quickly turns into hundreds of megabytes. Implementing `Closeable` (or binding to a `Lifecycle`) lets you unregister the listener and drop heavy buffers on teardown:

```kotlin
// FIX: Implement Closeable (or bind to Lifecycle) to unregister listeners
// and release heavy graphics buffers immediately on teardown.
class ThemePreviewController(
  private val themeService: ThemeService
) : Closeable {
  private var previews: List<Bitmap> = emptyList()

  init {
    themeService.addListener(this)
  }

  override fun close() {
    themeService.removeListener(this)
    previews = emptyList()
  }
}
```

*Based on a real leak in the Pixel Watch companion app.*

### Cancelled asynchronous teardowns

One of the trickier Kotlin leaks happens when cleanup code is launched inside a coroutine scope that gets cancelled at the exact same moment:

```kotlin
// LEAK: When the Fragment is destroyed, uiScope is cancelled immediately.
// The launched coroutine is aborted before cameraController.unbind() executes!
fun onClose() {
  uiScope.launch {
    cameraController?.unbind()
  }
}
```

Because `uiScope` is cancelled as part of teardown, the cleanup coroutine throws `CancellationException` before `unbind()` runs, leaving hardware buffers and preview surfaces pinned in memory. Wrapping teardown work in `NonCancellable` ensures it finishes:

```kotlin
// FIX: Run asynchronous teardown under NonCancellable so cleanup finishes
// even when the parent UI scope is being cancelled.
fun onClose() {
  uiScope.launch(NonCancellable) {
    cameraController?.unbind()
  }
}
```

*Based on a real leak in Google Camera.*

### Executor queue backlogs and reactive allocation churn

Not every memory spike is a permanent reference leak. Two allocation patterns show up constantly on heap graphs even when nothing is technically leaked forever:

When slow disk or database I/O blocks a single-threaded executor, thousands of pending lambdas pile up in unbounded task queues, retaining every string or context captured in their closures. Bounding queues (`LinkedBlockingQueue(capacity)`) and isolating slow I/O onto dedicated pools keeps heap growth in check. *(Based on a real issue in Google Photos.)*

Chaining multi-step collection transforms (`list.filter { ... }.groupBy { ... }.mapValues { ... }`) inside high-frequency Kotlin `Flow` emissions allocates dozens of intermediate lists and maps per frame. Flattening hot paths into single-pass loops and caching decoded immutable models cuts hundreds of megabytes of hourly GC churn. *(Based on a real issue in Google Home.)*

## Four ways to capture heap profiles with Perfetto

For local profiling, you don't need to touch your app's build files or add runtime dependencies to capture a heap profile. Perfetto provides three ways to record memory snapshots on a connected device (see [Recording Android traces locally](https://perfetto.dev/docs/getting-started/local-android-trace-recording) for the full cookbook). For field profiling, Android's [`ProfilingManager`](https://developer.android.com/topic/performance/tracing/profiling-manager/overview) API lets you collect Perfetto heap dumps directly from production devices.

### Quick capture with official CLI helper scripts

The fastest way to capture a Java heap dump or native heap profile from a connected Android device is with the standalone helper scripts in the [Perfetto repository](https://github.com/google/perfetto/tree/main/tools):

```bash
# Download the official helper scripts
curl -O https://raw.githubusercontent.com/google/perfetto/main/tools/java_heap_dump
curl -O https://raw.githubusercontent.com/google/perfetto/main/tools/heap_profile
chmod +x java_heap_dump heap_profile

# 1. Capture an ART Java/Kotlin heap graph snapshot
./java_heap_dump -n com.example.myapp -o ./heap_dump.perfetto-trace

# 2. Or profile C/C++ native heap allocations (heapprofd)
./heap_profile -n com.example.myapp -o ./native_profile_dir
```

You can also pass `--wait-for-oom` to `java_heap_dump` to capture a snapshot right when an `OutOfMemoryError` is thrown (see the [OOM heap dump guide](https://perfetto.dev/docs/getting-started/local-android-trace-recording#oom-heap-dump)).

### Browser-based recording and live monitoring with Memscope

If you prefer a graphical workflow:

1. Open [ui.perfetto.dev](https://ui.perfetto.dev) in Chrome or Edge and click **Record new trace** in the left sidebar.
2. Connect your Android device via WebUSB or ADB.
3. Under **Memory**, enable **Java heap dumps** (and optionally **Native heap profiling**) and enter your target package name (for example, `com.example.myapp`).
4. Click **Start Recording**, exercise the user journey in your app, and let the trace open automatically in the browser.

If you aren't sure *which* process is leaking yet, try [Memscope](https://perfetto.dev/docs/visualization/memscope) in the Perfetto sidebar. It connects over WebUSB, plots live per-process `anon_rss + swap` sparklines, and lets you click **Profile** on any growing process to grab periodic ART heap dumps, `smaps` snapshots, and native heap profiles in one click.

### Custom multi-source TraceConfig for timeline correlation

For trickier regressions, you often want a heap dump *plus* continuous process RSS, swap, and `/proc/[pid]/smaps` counters in the same trace. You can combine `android.java_hprof` with `linux.process_stats` in a single `.pftxt` [trace configuration](https://perfetto.dev/docs/concepts/config):

```protobuf
buffers: {
  size_kb: 65536
  fill_policy: DISCARD
}

# Periodically record RSS, swap, and oom_score_adj for timeline correlation
data_sources: {
  config {
    name: "linux.process_stats"
    process_stats_config {
      scan_all_processes_on_start: true
      proc_stats_poll_ms: 250
    }
  }
}

# Capture the ART Java/Kotlin object retention graph + smaps breakdown
data_sources: {
  config {
    name: "android.java_hprof"
    java_hprof_config {
      process_cmdline: "com.example.myapp"
      dump_smaps: true
    }
  }
}

duration_ms: 10000
```

Record the combined trace with `record_android_trace`:

```bash
curl -O https://raw.githubusercontent.com/google/perfetto/main/tools/record_android_trace
chmod +x record_android_trace
./record_android_trace -c memory_config.pftxt -o combined_memory.perfetto-trace
```

### Field profiling with ProfilingManager

Many memory leaks and crashes only surface in production, where you cannot attach a device over USB. On Android 15 (API level 35) and higher, Android's [`ProfilingManager`](https://developer.android.com/topic/performance/tracing/profiling-manager/overview) API lets your app capture Perfetto Java heap dumps and native heap profiles in the field and upload them for analysis. With [trigger-based profiling](https://developer.android.com/topic/performance/tracing/profiling-manager/trigger-based-capture), you can register for system events so the OS automatically captures a Perfetto trace and delivers it to your app. Triggers for background traces like ANRs are supported on Android 16 (API level 36) and higher, while triggers for OOMs and memory anomalies require Android 17 (API level 37).

If you want something that works out of the box, providers like [Crashlytics](https://firebase.google.com/docs/crashlytics/debug-oom-and-memory-limiter-errors#android-heap-dumps) offer an integrated end-to-end solution on top of `ProfilingManager`.

## Interactive visual forensics in the Perfetto Web UI

When you open a trace containing a Java heap dump in [ui.perfetto.dev](https://ui.perfetto.dev), Perfetto surfaces memory data in two places: on the timeline tracks and inside the [Heap Dump Explorer](https://perfetto.dev/docs/visualization/heap-dump-explorer) (plus the [Memory Overview](https://perfetto.dev/docs/visualization/memscope#memory-overview-post-hoc-memory-triage) page if your trace includes `smaps` snapshots).

### Finding the heap snapshot on the timeline

In the timeline view, expand your application's process track group. You'll see an **ART heap dump** track with a diamond marker for each captured snapshot:

![ART heap dump diamond marker in the process track group](profile-diamond.png)

Clicking any diamond marker opens the interactive flamegraph panel for that point in time.

### Reading the Heap Dump Explorer and Flamegraph

The [Heap Dump Explorer](https://perfetto.dev/docs/visualization/heap-dump-explorer) (from the left sidebar, or via **Open in Heapdump Explorer** on any flamegraph node) puts Overview, Flamegraph, Classes, Objects, Dominators, Bitmaps, Strings, Arrays, and OOM Callstack tabs in one workspace:

![Perfetto Heap Dump Explorer showing flamegraphs, class tables, and bitmap metadata](heap-dump-explorer.png)

Three things to keep in mind when reading a heap flamegraph in Perfetto:

First, switch from Object Size to Dominated Object Size. If you sort raw heap objects by *Object Size* along shortest paths, the top entries in almost every Android app will be `byte[]`, `java.lang.String`, `int[]`, and `java.lang.Object[]`. That tells you *what* the bytes are made of, not *why* they're alive. Switching the metric dropdown to **Dominated Object Size** reorganizes the flamegraph around the [dominator tree](https://perfetto.dev/docs/visualization/heap-dump-explorer#dominators) so each node's width shows the exact memory that would be freed if that object became unreachable.

Second, look for a tall "leak column" and pivot on suspects. In a healthy heap, retained memory fans out across independent subsystems. In a leak, you'll see a tall, un-narrowing column descending from a GC root (like `ViewRootImpl`, an `ActivityResultRegistry`, or a static singleton) straight into dozens of retained `Fragment`, `View`, or controller instances. The filter bar helps cut through noise: `SS:` shows matching stacks, `HF: java.lang.Object[]` hides container noise, and `P: MyClass` [pivots the flamegraph](https://perfetto.dev/docs/visualization/heap-dump-explorer#pivot) around a specific class:

![Flamegraph of an ART Java heap dump showing object retention hierarchy](java-heap-graph.png)

Third, check `[native]` nodes and the Bitmaps gallery. On Android 13 and higher, Perfetto pulls native allocations registered via `NativeAllocationRegistry` and shows them as `[native]` child nodes in the flamegraph. In the Heap Dump Explorer's [Bitmaps gallery](https://perfetto.dev/docs/visualization/heap-dump-explorer#bitmaps), you can inspect decoded `android.graphics.Bitmap` dimensions, duplicate content hashes, and retention paths to see if retained views are holding oversized image assets.

## Querying heap graphs at any scale with PerfettoSQL

Visual flamegraphs are great for interactive exploration, but sometimes you want exact numbers, custom filters, or automated regression checks. Every heap dump loaded into Perfetto sits inside a SQLite engine backed by [PerfettoSQL](https://perfetto.dev/docs/analysis/perfetto-sql-getting-started) and the [Perfetto Standard Library](https://perfetto.dev/docs/analysis/stdlib-docs) (see the [Analyzing Android Traces cookbook](https://perfetto.dev/docs/getting-started/android-trace-analysis#memory-metrics) for more process memory recipes).

You can run these queries in the browser by clicking **Query (SQL)** in the left sidebar of `ui.perfetto.dev`:

![Perfetto Web UI Query (SQL) editor and interactive results grid](perfettosql-query-grid.png)

### Four PerfettoSQL queries for memory leak hunting

#### Orienting: Heap size vs. process RSS and swap

Start by checking how many heap snapshots are in the trace, how much of the Java heap is reachable from GC roots, and how the Java heap compares to total process `anon_rss_and_swap`:

```sql
INCLUDE PERFETTO MODULE android.memory.heap_graph.heap_graph_stats;

SELECT
  upid,
  graph_sample_ts,
  total_heap_size / (1024 * 1024) AS total_heap_mb,
  reachable_heap_size / (1024 * 1024) AS reachable_heap_mb,
  total_obj_count,
  reachable_obj_count,
  anon_rss_and_swap_size / (1024 * 1024) AS anon_rss_and_swap_mb,
  oom_score_adj
FROM android_heap_graph_stats
ORDER BY graph_sample_ts;
```

#### Finding classes that dominate retained memory

Instead of grouping by raw `self_size`, use `android.memory.heap_graph.class_summary_tree` to compute cumulative retained memory (`cumulative_size`) dominated by each class along the shortest-path tree from GC roots:

```sql
INCLUDE PERFETTO MODULE android.memory.heap_graph.class_summary_tree;

SELECT
  name AS class_name,
  root_type,
  self_count,
  self_size / 1024 AS self_kb,
  cumulative_count,
  cumulative_size / (1024 * 1024) AS retained_mb
FROM android_heap_graph_class_summary_tree
ORDER BY cumulative_size DESC
LIMIT 25;
```

#### Pinpointing exact leak instances in the dominator tree

Once you spot a suspicious class (or want to find the single object instance dominating the most memory in the process), query `android.memory.heap_graph.dominator_tree`:

```sql
INCLUDE PERFETTO MODULE android.memory.heap_graph.dominator_tree;

SELECT
  d.id AS object_id,
  c.name AS class_name,
  d.dominated_obj_count,
  d.dominated_size_bytes / (1024 * 1024.0) AS dominated_mb,
  d.depth,
  d.idom_id AS immediate_dominator_id
FROM heap_graph_dominator_tree d
JOIN heap_graph_object o ON d.id = o.id
JOIN heap_graph_class c ON o.type_id = c.id
ORDER BY d.dominated_size_bytes DESC
LIMIT 20;
```

#### Inspecting the exact field holding a reference alive

To see *which field* on a parent object (`owner_id`) retains a leaked child object (`owned_id`), query `heap_graph_reference`:

```sql
SELECT
  r.owner_id,
  oc.name AS owner_class,
  r.field_name,
  r.owned_id AS referent_id,
  rc.name AS referent_class,
  ro.self_size
FROM heap_graph_reference r
JOIN heap_graph_object oo ON r.owner_id = oo.id
JOIN heap_graph_class oc ON oo.type_id = oc.id
JOIN heap_graph_object ro ON r.owned_id = ro.id
JOIN heap_graph_class rc ON ro.type_id = rc.id
WHERE rc.name LIKE '%MyLeakedFragment%';
```

This shows right away whether the retaining reference is a synthetic lambda capture (`this$0`), a listener list (`mOnPreDrawListeners`), or a static map entry.

### Automating local & CI checks with `trace_processor`

Because the same SQL engine ships as a standalone CLI binary ([`trace_processor` CLI](https://perfetto.dev/docs/reference/trace-processor-cli)) and a Python package ([Trace Processor Python API](https://perfetto.dev/docs/analysis/trace-processor-python) and [Batch Trace Processor](https://perfetto.dev/docs/analysis/batch-trace-processor) via `pip install perfetto`), you can run these queries in local scripts or CI integration tests:

```bash
# Run a PerfettoSQL leak check directly from the command line
trace_processor_shell -q check_leaks.sql ./heap_dump.perfetto-trace
```

Or in Python as part of an automated UI test suite:

```python
from perfetto.trace_processor import TraceProcessor

with TraceProcessor(trace='heap_dump.perfetto-trace') as tp:
  df = tp.query('''
    INCLUDE PERFETTO MODULE android.memory.heap_graph.class_summary_tree;
    SELECT name, cumulative_size
    FROM android_heap_graph_class_summary_tree
    WHERE name LIKE 'com.example.myapp.%'
    ORDER BY cumulative_size DESC
    LIMIT 10;
  ''').as_pandas_dataframe()
  print(df)
```

### Warehouse-scale fleet analysis with BigTrace

What if you have 10,000 traces from automated lab devices or field telemetry and want to know which classes leak most often across your user base?

Downloading 10,000 multi-megabyte trace files to one machine is slow and painful. That's why Perfetto includes BigTrace.

![BigTrace distributed architecture diagram showing client, orchestrator, and stateless trace processor workers](bigtrace-diagram.png)

At Google, we use this approach to group individual heap profiles into clusters of leaks. Grouping fleet-wide snapshots by their retaining dominator chains helps us spot common root causes and rank what to fix first by incident count and memory impact.

BigTrace distributes trace processing across a stateless cluster of `trace_processor` workers over gRPC, deployable [locally on one machine with Docker](https://perfetto.dev/docs/deployment/deploying-bigtrace-on-a-single-machine) or [at cluster scale on Kubernetes](https://perfetto.dev/docs/deployment/deploying-bigtrace-on-kubernetes) with traces in cloud object storage, and works with analytical engines like ClickHouse. Using the Python client (`perfetto.bigtrace.api`), you can run one PerfettoSQL query across thousands of remote traces in seconds and aggregate the results into a Pandas DataFrame:

```python
import perfetto.bigtrace.api

client = perfetto.bigtrace.api.Bigtrace(orchestrator_address="127.0.0.1:5051")

traces = [
    "/gcs/my-trace-bucket/o/trace_0001.perfetto-trace",
    "/gcs/my-trace-bucket/o/trace_0002.perfetto-trace",
    # ... thousands of traces in cloud storage
]

query = """
INCLUDE PERFETTO MODULE android.memory.heap_graph.class_summary_tree;

SELECT
  name AS class_name,
  MAX(cumulative_size) AS peak_retained_bytes
FROM android_heap_graph_class_summary_tree
WHERE cumulative_size > 10 * 1024 * 1024
GROUP BY name;
"""

fleet_df = client.query(traces=traces, sql_query=query)
print(
    fleet_df.groupby("class_name")["peak_retained_bytes"]
    .agg(["count", "mean", "max"])
    .sort_values(by="max", ascending=False)
)
```

## Pairing Perfetto traces with AI coding agents

Even with good visualizers and SQL tables, root-causing a leak usually means jumping back and forth between two worlds. The trace tells you *what* object graph is alive (`ActivityResultRegistry$3` -> `PhotoAttachmentLauncher$$ExternalSyntheticLambda0` -> `PhotoAttachmentLauncher` -> `ComposeMessageFragment`), while your repo tells you *why* that reference exists and how to break it without regressing behavior.

To connect the two, Perfetto ships an open-source [agentskills.io](https://agentskills.io) skill for AI coding agents (supporting Claude Code, Codex, OpenCode, Cursor, Antigravity, and any agent that reads `SKILL.md` workflows). See the [Cookbook: Using AI with Perfetto](https://perfetto.dev/docs/getting-started/using-ai) and [AI memory debugging workflows](https://perfetto.dev/docs/getting-started/android-trace-analysis#using-ai) for setup details.

You can install it in one command:

```bash
# Claude Code
/plugin marketplace add google/perfetto@ai-agents

# Or install into any coding agent directory
curl -fsSL https://get.perfetto.dev/agents-install | python3 - --target .claude/skills
```

The skill bundles a `trace_processor` wrapper alongside workflows for single-dump dominator triage (`heap_dump.md`), duplicate object and caching analysis (`heap_dump_caching_optimizer.md`), and multi-trace fleet clustering (`heap_dump_cluster.md`). Because the agent runs inside your workspace, it can query the trace, read your Kotlin or Java source files, patch the bug, and run unit tests to verify the fix.

Here are three illustrative walkthroughs modeled on real bugs we've fixed with this workflow.

### Example 1: Tracing a heap dump leak straight to the source file

Here, a developer points a coding agent at a `.perfetto-trace` file after opening and closing an attachment sheet five times:

> **Developer:**
> I recorded a heap dump at `./traces/photo_picker_leak.perfetto-trace` after opening and dismissing the attachment sheet 5 times. Can you check if we're leaking memory and find where in our codebase it's coming from?
>
> **Agent:**
> I'll analyze `./traces/photo_picker_leak.perfetto-trace` using the Perfetto heap dump triage workflow.
>
> *[Tool Call: Runs `trace_processor` with `triage_dominator_path.sql` and `heap_graph_reference` queries]*
>
> Heap Dump Findings (`com.example.chatapp`, sampled at `t = 14.82s`):
> * Total reachable Java heap: 194.6 MB (`anon_rss_and_swap`: 312.4 MB)
> * Primary dominator bottleneck: `androidx.activity.result.ActivityResultRegistry$3` dominates 142.3 MB across 5 destroyed instances of `com.example.chatapp.composer.AttachmentSheetFragment`.
> * Exact reference chain (`heap_graph_reference`):
>   ```text
>   [ROOT_STICKY_CLASS] MainActivity
>     └── mActivityResultRegistry (ActivityResultRegistry)
>          └── mKeyToCallback (HashMap)
>               └── PhotoAttachmentLauncher$$ExternalSyntheticLambda0 (this$0)
>                    └── PhotoAttachmentLauncher.fragment
>                         └── AttachmentSheetFragment (5 instances, retaining 142.3 MB)
>   ```
>
> *[Tool Call: Searches workspace repository for `class PhotoAttachmentLauncher`]*
>
> Root cause in `app/src/main/java/com/example/chatapp/composer/PhotoAttachmentLauncher.kt:27`:
> ```kotlin
> launcher = fragment.requireActivity().activityResultRegistry.register(
>   "attachment_picker",
>   ActivityResultContracts.GetContent(),
>   ::onAttachmentSelected
> )
> ```
> Because `register(key, contract, callback)` is called on `requireActivity().activityResultRegistry` without passing `fragment` as the `LifecycleOwner`, the callback lambda (`::onAttachmentSelected`) stays registered in `MainActivity.mActivityResultRegistry.mKeyToCallback` for the lifetime of `MainActivity`. Each time `AttachmentSheetFragment` is dismissed and recreated, another `Fragment` instance and its decoded thumbnail `Bitmap` cache (~28.4 MB per instance) stay pinned in memory.
>
> Proposed fix: pass `fragment` as the `LifecycleOwner` (or use `fragment.registerForActivityResult(...)`) so `ActivityResultRegistry` removes the callback when `fragment.lifecycle` reaches `DESTROYED`:
> ```kotlin
> launcher = fragment.requireActivity().activityResultRegistry.register(
>   "attachment_picker",
>   fragment, // Automatically unregisters on Fragment ON_DESTROY
>   ActivityResultContracts.GetContent(),
>   ::onAttachmentSelected
> )
> ```

### Example 2: Catching a cancelled coroutine teardown and writing the regression test

An agent can also connect a heap graph retention signature to a concurrency race, then write and run a unit test proving the fix works.

> **Developer:**
> We have an intermittent leak in `./traces/camera_preview_leak.perfetto-trace` where `CameraPreviewController` and its surface buffers stay alive after swiping back from the scanner screen. Why didn't our `onClose()` cleanup release it? Can you fix it and write a unit test that reproduces the race?
>
> **Agent:**
> Let me inspect the retention chain for `CameraPreviewController` in `./traces/camera_preview_leak.perfetto-trace` and cross-reference it with `onClose()` in your source tree.
>
> *[Tool Call: Queries `android_heap_graph_class_summary_tree` and `heap_graph_reference` via `trace_processor`]*
> *[Tool Call: Views `app/src/main/java/com/example/scanner/CameraPreviewController.kt`]*
>
> Diagnosis (aborted asynchronous teardown):
> 1. In the Perfetto trace, `CameraPreviewController` retains 64.8 MB (including `[native]` hardware buffer references) and is still registered as an active frame listener inside `CameraSessionManager.activeListeners`.
> 2. In `CameraPreviewController.kt:84`:
>    ```kotlin
>    fun onClose() {
>      uiScope.launch {
>        cameraSessionManager.unbind(this@CameraPreviewController)
>      }
>    }
>    ```
> 3. `ScannerFragment.onDestroyView()` calls `controller.onClose()` and immediately cancels `uiScope` on the next line. Because `uiScope.launch { ... }` dispatches asynchronously, the parent scope is cancelled *before* the coroutine body starts, aborting with `CancellationException` before `cameraSessionManager.unbind(...)` ever runs.
>
> *[Tool Call: Edits `CameraPreviewController.kt` to run cleanup under `NonCancellable`]*
> *[Tool Call: Creates `app/src/test/java/com/example/scanner/CameraPreviewControllerTest.kt` using `kotlinx-coroutines-test`]*
> *[Tool Call: Runs `./gradlew :app:testDebugUnitTest --tests "com.example.scanner.CameraPreviewControllerTest"`]*
>
> Fix and regression test verified:
> 1. Updated `CameraPreviewController.onClose()` to run cleanup under `NonCancellable`:
>    ```kotlin
>    fun onClose() {
>      uiScope.launch(NonCancellable) {
>        cameraSessionManager.unbind(this@CameraPreviewController)
>      }
>    }
>    ```
> 2. Added `CameraPreviewControllerTest.unbindCompletesEvenWhenUiScopeIsImmediatelyCancelled`:
>    ```kotlin
>    @Test
>    fun unbindCompletesEvenWhenUiScopeIsImmediatelyCancelled() = runTest {
>      val fakeSessionManager = FakeCameraSessionManager()
>      val uiScope = CoroutineScope(StandardTestDispatcher(testScheduler) + Job())
>      val controller = CameraPreviewController(fakeSessionManager, uiScope)
>
>      // Trigger close and immediately cancel the UI scope before advancing dispatchers
>      controller.onClose()
>      uiScope.cancel()
>      advanceUntilIdle()
>
>      assertThat(fakeSessionManager.unboundControllers).containsExactly(controller)
>    }
>    ```
> 3. Executed `:app:testDebugUnitTest`: PASS (fails without `NonCancellable`, passes with the fix).

At Google, we use this loop for grounding: the agent finds a leak from a heap profile, writes a test to reproduce it, checks a fresh heap profile from that test to confirm it actually reproduces the leak, and reuses the same test as the regression test for its fix. Only after those checks pass does a human reviewer get pinged with the analysis and patch. In practice, it's test-driven development applied to memory leaks.

### Example 3: Clustering 50 heap dumps across a release

When triaging a batch of heap dumps from a test lab or beta population, opening traces one by one doesn't scale. The Perfetto AI skill includes a clustering pipeline (`cluster_paths.py` + `summarize_clusters.py`) that extracts dominator paths across traces, normalizes dynamic instance counts, vectorizes paths with TF-IDF, picks cluster count `K` via Silhouette scores, and collapses wrapper chains into root causes:

> **Developer:**
> I have 50 heap dump traces from our weekend UI stress test in `~/stress_test_dumps/`. Can you cluster the dominator paths across all 50 traces and tell me how many distinct memory leaks we actually have?
>
> **Agent:**
> I'll run the Perfetto fleet clustering workflow (`heap_dump_cluster.md`) across all 50 traces in `~/stress_test_dumps/`.
>
> *[Tool Call: Batch-extracts dominator paths from 50 traces using `triage_dominator_path.sql`]*
> *[Tool Call: Runs `cluster_paths.py` (TF-IDF + Silhouette-optimized K-Means) and `summarize_clusters.py`]*
>
> Fleet clustering report (50 traces, optimal K = 3, Silhouette score 0.84):
>
> Rather than 50 separate issues, the dumps collapse into 3 distinct root-cause clusters:
>
> | Cluster | Traces Affected | Avg Dominated Size | Collapsed Root Attribution Chain | Root Cause Hypothesis |
> | :--- | :--- | :--- | :--- | :--- |
> | Cluster 1 | 29 / 50 (58%) | 88.4 MB | `ViewRootImpl` -> `ViewTreeObserver` -> `TooltipOverlay$$ExternalSyntheticLambda1` -> `TooltipOverlay` | Unregistered `OnPreDrawListener` in `TooltipOverlay.kt` retaining detached view hierarchies. |
> | Cluster 2 | 14 / 50 (28%) | 54.1 MB | `MediaCacheSingleton` -> `LruCache` -> `VideoFrameBitmapWrapper` -> `android.graphics.Bitmap` | Un-evicted high-resolution preview bitmaps missing size-based `sizeOf()` override in `MediaCacheSingleton.kt`. |
> | Cluster 3 | 7 / 50 (14%) | 31.7 MB | `[ROOT_JNI_GLOBAL]` -> `NativeFrameProcessor` -> `byte[]` | JNI global reference (`NewGlobalRef`) allocated during video export without matching `DeleteGlobalRef` on error paths. |

## Try it on your app

Start by grabbing a snapshot with `./java_heap_dump` (or live via [Memscope](https://perfetto.dev/docs/visualization/memscope)) and opening it in the [Heap Dump Explorer](https://perfetto.dev/docs/visualization/heap-dump-explorer) at [ui.perfetto.dev](https://ui.perfetto.dev). From there, you can automate checks with the `android.memory.heap_graph.*` modules in [PerfettoSQL](https://perfetto.dev/docs/analysis/perfetto-sql-getting-started), scale across a fleet with [BigTrace](https://perfetto.dev/docs/deployment/deploying-bigtrace-on-kubernetes), or wire up the [Perfetto AI Skill](https://perfetto.dev/docs/getting-started/using-ai) in your coding agent.

If you run into an interesting leak pattern or write a useful PerfettoSQL memory query, share it on [Perfetto GitHub Discussions](https://github.com/google/perfetto/discussions).
