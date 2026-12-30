# Trace Analysis Overview

Looking at a trace on a timeline is a good way to understand what happened in
that one trace. It doesn't work as well for questions like "how long does this
function usually take?" or "did this get slower in the last release?". For
these, you want to treat the trace as data and query it.

This page explains how trace analysis works in Perfetto and which tools to use,
depending on what you are trying to do.

## How it works

Traces are designed to be fast to record, not easy to analyze. A Perfetto trace
is a long list of low-level events, such as "thread 123 started running on CPU
2", and other trace formats all have their own way of representing these.

**Trace Processor** is the library which makes sense of this. It parses the
trace, whether it's in Perfetto's own format or
[one of the others we support](/docs/getting-started/other-formats.md), and
turns it into a set of tables. For example, the `slice` table has a row for
every slice and the `sched` table has a row for every time a thread ran on a
CPU.

You query these tables using **PerfettoSQL**, which is SQL with some additions
for working with traces. It comes with a **standard library** of tables, views
and functions for common things like CPU usage, memory and app startups, so you
often don't need to work with the raw tables at all.

All the tools below are built on Trace Processor, including the Perfetto UI.
This means you can write a query in one of them and use it in any of the others.

## From one trace to many

Most analysis starts with somebody looking at a single trace and ends up as a
script or a dashboard. As an example, say your app feels slow and you want to
know which slices on its main thread are taking the most time.

### Exploring a trace

Start by opening the trace in the [Perfetto UI](https://ui.perfetto.dev) and
running a query in the "Query (SQL)" tab:

```sql
INCLUDE PERFETTO MODULE slices.with_context;

SELECT name, COUNT(*) AS count, SUM(dur) / 1e6 AS total_ms
FROM thread_slice
WHERE process_name = 'com.example.myapp' AND is_main_thread
GROUP BY name
ORDER BY total_ms DESC
LIMIT 10;
```

You can change the query and run it again until it shows you what you need. You
can also show the results on the timeline as [debug tracks](debug-tracks.md).

If you prefer the command line, the
[Trace Processor shell](/docs/getting-started/command-line-analysis.md) runs the
same queries. If you don't want to write SQL, try the
[Data Explorer](/docs/visualization/data-explorer.md) in the UI.

### Writing a script

Once you have a query which you want to run regularly or whose results you want
to plot, use the [Python API](trace-processor-python.md). This gives you the
results as a Pandas DataFrame:

```python
from perfetto.trace_processor import TraceProcessor

QUERY = """..."""  # The query from above.

with TraceProcessor(trace='trace.pftrace') as tp:
  df = tp.query(QUERY).as_pandas_dataframe()
```

If you want to do this from C++ instead, you can embed the
[Trace Processor library](trace-processor.md) in your program.

### Analyzing many traces

A single trace might not be representative. If you have a set of traces, e.g.
from a benchmark or from different devices,
[Batch Trace Processor](batch-trace-processor.md) runs a query on all of them at
once:

```python
import glob
from perfetto.batch_trace_processor.api import BatchTraceProcessor

with BatchTraceProcessor(glob.glob('traces/*.pftrace')) as btp:
  df = btp.query_and_flatten(QUERY)
```

### Tracking metrics over time

If you are building something longer lived, like a dashboard or a system which
detects regressions, use [Trace Summarization](trace-summary.md). You write a
spec describing your metrics and get the results as a protobuf which always has
the same structure, so your tools don't need to change every time a query does.

## Where to go next

If you're new to PerfettoSQL, start with
[Getting Started with PerfettoSQL](perfetto-sql-getting-started.md). It explains
the main tables and how to query them. After that:

- [Standard Library](stdlib-docs.autogen) lists all the modules you can use.
  It's worth looking here before writing a complicated query yourself.
- [PerfettoSQL Syntax](perfetto-sql-syntax.md) covers what PerfettoSQL adds to
  normal SQL, such as creating your own functions, tables and views.
- [Analyzing Android Traces](/docs/getting-started/android-trace-analysis.md)
  has example queries for common problems on Android.
