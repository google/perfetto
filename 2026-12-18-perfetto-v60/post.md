---
title: Perfetto v60
author: @perfetto-team
summary: This cycle we launched the Perfetto blog. Perfetto v60.0 makes TraceBufferV2 the default trace buffer, so long traces lose less data and use less memory. The UI adds new Android views, custom track dimensions and slice histogram brushing.
---

This cycle we launched the Perfetto blog. Perfetto v60.0 makes TraceBufferV2 the default trace buffer, so long traces lose less data and use less memory. The UI adds new Android views, custom track dimensions and slice histogram brushing. Read the breaking changes before you upgrade.

## The Perfetto blog

Perfetto has a blog! [perfetto.dev/blog](/blog/) is our new home for release notes like these, real performance investigations and stories from building Perfetto.

Read our first two case studies to see Perfetto in action. [@shaibarack](https://github.com/shaibarack) [finds and fixes Android memory leaks with Perfetto, SQL and AI agents](/blog/hunting-android-memory-leaks), and [@goldenluk](https://github.com/goldenluk) [tracks down a 1 GB ViewTreeObserver leak](/blog/diagnosing-1gb-viewtreeobserver-leak). A big thank you to both of them for sharing their work.

More case studies are on the way. [Engineering posts](/blog/a-blog-for-perfetto) are coming too, on making the SDK faster, scrolling through gigabytes of trace data in the UI and Perfetto's own protobuf library. Follow the [Atom feed](/blog/atom.xml) to catch each one as it lands.

If Perfetto helped you solve a performance problem, we want to publish your story. The [blog README](https://github.com/google/perfetto/blob/blog/README.md) explains how to send one.

## TraceBufferV2 by default

Perfetto's tracing service keeps trace data in a memory buffer before it writes the trace out. From v60, the service uses a rewritten buffer, TraceBufferV2, by default ([design doc](https://perfetto.dev/docs/design-docs/trace-buffer)). It makes long traces more reliable.

- [Long traces](https://perfetto.dev/docs/concepts/config#long-traces) that write to a file no longer lose a data source partway through. TraceBufferV1 sometimes dropped all later data from a data source that was idle while the service wrote the buffer to the file.
- Ring buffer traces no longer show the same event more than once. TraceBufferV1 sometimes duplicated events after the buffer wrapped.

It also uses much less memory. A trace config sizes each buffer for bursts of activity, for example 10 MiB, but the device is idle most of the time. Before, a long trace kept the whole buffer in memory anyway. Now TraceBufferV2 packs the data after each read and returns the unused memory to the system. In 24-hour traces on Android phones, a 10 MiB buffer now keeps about 2 MiB in memory.

If you hit a problem, set `buffer_type { v1 {} }` on that buffer and [file a bug](https://github.com/google/perfetto/issues). We will soon remove TraceBufferV1 in 27Q2.

## Android process states

Process state tracks show the process state, freezer state, OOM score and capabilities of each Android app over time. Use them to see when an app went to the background, when Android froze it and when its process exited. Select an area to get residency, transitions, starts and exits for the selected apps ([#8720](https://github.com/google/perfetto/pull/8720)). The tracks need the `android.process_state` data source.

![Android process states](process-state.png)

## Input latency, stage by stage

When you select a slice of an Android input event, arrows follow it from InputReader through the app to the frame that the app drew. The "Input Lifecycle" tab shows how long each stage took, so you can see where the time went ([#8092](https://github.com/google/perfetto/pull/8092)).

![Input latency, stage by stage](input-lifecycle.png)

## Custom track dimensions

Producers can now label tracks with their own dimensions through [`TrackDescriptor.dimensions`](https://perfetto.dev/docs/reference/trace-packet-proto#TrackDimension), for example the rank of each process in a training job. The UI shows them as chips on tracks and in the slice details panel.

![Custom track dimensions](track-dimensions.png)

## Slice histogram brushing

In the duration histogram of the slice details panel, drag across a range, for example the slow tail. Then click "Add debug track for selection" to see only those slices on the timeline ([#9077](https://github.com/google/perfetto/pull/9077)).

![Slice histogram brushing](histogram-brush-debug-track.gif)

## Arrow tables in Python

Python query results now convert to Arrow tables with [`as_arrow_table()`](https://perfetto.dev/docs/analysis/trace-processor-python#query). They also support the Arrow PyCapsule interface, so Polars, DuckDB and PyArrow can read them directly.

```python
import polars as pl
from perfetto.trace_processor import TraceProcessor

with TraceProcessor(trace='trace.pftrace') as tp:
  # A pyarrow.Table with typed columns.
  table = tp.query('SELECT name, dur FROM slice').as_arrow_table()
  # Polars, DuckDB and PyArrow read query results directly.
  df = pl.DataFrame(tp.query('SELECT name, dur FROM slice'))
```

## Sampling errors in stack profiles

Profilers that write the common StackSample format can now record failed samples, for example when a stack does not unwind. Set [`StackSample.error`](https://perfetto.dev/docs/getting-started/converting#reporting-sampling-errors) to a builtin kind, or name your own kind. Trace Processor counts each kind in the stats table, and the UI shows them on the Overview page. A profile now shows how much data is missing and why ([#8338](https://github.com/google/perfetto/pull/8338)).

```sql
SELECT name, severity, value
FROM stats
WHERE name GLOB 'stack_sample_*' AND value > 0;
```

## More Linux platforms

The official Linux binaries now build against Debian Bullseye, so they run on many more distributions.

- On `linux-amd64`, `trace_processor_shell` and `traceconv` need `GLIBC_2.23` (Ubuntu 16.04), and the other binaries need `GLIBC_2.17`. Before, they needed `GLIBC_2.34`.
- The Linux ARM64 and PPC64 binaries now load on kernels with 64 KiB pages.
- `trace_processor_shell` and the tracing service now build and run on big-endian hosts such as `s390x`.

## Also in v60

- [Memscope](https://perfetto.dev/docs/visualization/memscope) shows native allocation stacks with demangled names and can hide "System" and "Runtime" frames.
- Overview > Statistics draws histogram stats, such as `heapprofd` unwind times, as bucketed charts.
- The [Perfetto AI skill](https://perfetto.dev/docs/getting-started/using-ai) adds Android memory workflows for system traces and Java heap dumps.
- The SDK now allocates per-thread data source state only when a thread starts tracing. A thread that never traces uses 288 bytes, down from about 26 KB ([#9149](https://github.com/google/perfetto/pull/9149)).

## Breaking changes and deprecations

- Pass `--allow-sql-file-access` (`Config::enable_sql_file_access` when you embed Trace Processor) to use `ATTACH DATABASE` and `DETACH DATABASE`. Attached files open read-only, and `VACUUM` always fails.
- Update queries that read `sys_stats` devfreq counters. They now go to `devfreq_<dev>` tracks of type `linux_device_frequency`, the same tracks as ftrace devfreq.
- Update queries that match `heap_graph_object.root_type` in ART `.hprof` dumps. The values now start with `ROOT_`, as in proto heap graphs.
- `TracingSession::StartBlocking()` and `SetOnStartCallback()` now need a tracing service from Android 11 or later on the system backend.
- We deprecated TraceBufferV1 and will remove it in 27Q2.

## First-time contributors

Thanks to everyone who contributed to v60, and welcome to our 30 first-time contributors.

- [@the0cp](https://github.com/the0cp) made their first contribution in [#7901](https://github.com/google/perfetto/pull/7901)
- [@ouchihao](https://github.com/ouchihao) made their first contribution in [#7940](https://github.com/google/perfetto/pull/7940)
- [@iii-i](https://github.com/iii-i) made their first contribution in [#7994](https://github.com/google/perfetto/pull/7994)
- [@xldrx](https://github.com/xldrx) made their first contribution in [#8018](https://github.com/google/perfetto/pull/8018)
- [@gargarnav](https://github.com/gargarnav) made their first contribution in [#8053](https://github.com/google/perfetto/pull/8053)
- [@chihchiehhung](https://github.com/chihchiehhung) made their first contribution in [#8255](https://github.com/google/perfetto/pull/8255)
- [@c2a](https://github.com/c2a) made their first contribution in [#8310](https://github.com/google/perfetto/pull/8310)
- [@Ecordonnier](https://github.com/Ecordonnier) made their first contribution in [#8353](https://github.com/google/perfetto/pull/8353)
- [@ajayrbharadwaj](https://github.com/ajayrbharadwaj) made their first contribution in [#8425](https://github.com/google/perfetto/pull/8425)
- [@islamElbanna](https://github.com/islamElbanna) made their first contribution in [#8429](https://github.com/google/perfetto/pull/8429)
- [@AtlasICL](https://github.com/AtlasICL) made their first contribution in [#8440](https://github.com/google/perfetto/pull/8440)
- [@virtosubogdan](https://github.com/virtosubogdan) made their first contribution in [#8532](https://github.com/google/perfetto/pull/8532)
- [@alonsopf89](https://github.com/alonsopf89) made their first contribution in [#8621](https://github.com/google/perfetto/pull/8621)
- [@danielrall](https://github.com/danielrall) made their first contribution in [#8644](https://github.com/google/perfetto/pull/8644)
- [@markushi](https://github.com/markushi) made their first contribution in [#8647](https://github.com/google/perfetto/pull/8647)
- [@idyury](https://github.com/idyury) made their first contribution in [#8663](https://github.com/google/perfetto/pull/8663)
- [@dancerj](https://github.com/dancerj) made their first contribution in [#8698](https://github.com/google/perfetto/pull/8698)
- [@antonio-bigan](https://github.com/antonio-bigan) made their first contribution in [#8719](https://github.com/google/perfetto/pull/8719)
- [@cmasone](https://github.com/cmasone) made their first contribution in [#8741](https://github.com/google/perfetto/pull/8741)
- [@Morgawr](https://github.com/Morgawr) made their first contribution in [#8744](https://github.com/google/perfetto/pull/8744)
- [@aliasgar81](https://github.com/aliasgar81) made their first contribution in [#8759](https://github.com/google/perfetto/pull/8759)
- [@ilanafibert-afk](https://github.com/ilanafibert-afk) made their first contribution in [#8807](https://github.com/google/perfetto/pull/8807)
- [@colibie](https://github.com/colibie) made their first contribution in [#8812](https://github.com/google/perfetto/pull/8812)
- [@swapnilpatil-g](https://github.com/swapnilpatil-g) made their first contribution in [#8813](https://github.com/google/perfetto/pull/8813)
- [@jorenham](https://github.com/jorenham) made their first contribution in [#8847](https://github.com/google/perfetto/pull/8847)
- [@sinhaparth5](https://github.com/sinhaparth5) made their first contribution in [#8942](https://github.com/google/perfetto/pull/8942)
- [@jimblacklercorp](https://github.com/jimblacklercorp) made their first contribution in [#9042](https://github.com/google/perfetto/pull/9042)
- [@satorux](https://github.com/satorux) made their first contribution in [#9092](https://github.com/google/perfetto/pull/9092)
- [@lannychan25](https://github.com/lannychan25) made their first contribution in [#9093](https://github.com/google/perfetto/pull/9093)
- [@dkroymann-snap](https://github.com/dkroymann-snap) made their first contribution in [#9140](https://github.com/google/perfetto/pull/9140)

*Full details are in the [v60.0 changelog](https://github.com/google/perfetto/blob/v60.0/CHANGELOG) and the [list of changes on GitHub](https://github.com/google/perfetto/compare/v59.2...v60.0). Download v60.0 from the [releases page](https://github.com/google/perfetto/releases/tag/v60.0), read the docs at [perfetto.dev](https://perfetto.dev/docs/), open [ui.perfetto.dev](https://ui.perfetto.dev/), or ask questions on [Discord](https://discord.gg/35ShE3A).*
