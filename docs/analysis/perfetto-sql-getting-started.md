# Getting Started with PerfettoSQL

PerfettoSQL is the dialect of SQL you use to query traces in Perfetto. This page
explains how trace data is organized and how to write queries for it.

## Overview of Trace Querying

The Perfetto UI is good for looking around a trace, but some questions are
easier to answer with a query, e.g. "what was the average duration of this
slice?". You can also turn the results of a query into tracks on the timeline.

You can run queries in the UI, which is what this page uses, or in the
[Trace Processor shell](trace-processor.md) and the
[Python API](trace-processor-python.md). To run the same query on many traces,
use [Batch Trace Processor](batch-trace-processor.md).

## Core Concepts

### Events

A trace is a collection of events with timestamps. Timestamps are in nanoseconds
but don't start from 0 at the beginning of the trace. See
[Timestamps](#timestamps) for how to work with them.

There are two types of events: slices and counters.

#### Slices

![Examples of slices](/docs/images/slices.png)

A slice is an interval of time with some data describing what was happening
during it. For example:

- Atrace slices on Android
- Userspace slices from Chrome

#### Counters

![Examples of counters](/docs/images/counters.png)

A counter is a value which varies over time. For example:

- CPU frequency for each CPU core
- RSS memory events - both from the kernel and polled from /proc/stats
- atrace counter events from Android
- Chrome counter events

### Tracks

A track is a group of events of the same type with the same context, such as a
thread (`utid`), a process (`upid`) or a CPU. For example:

- Sync userspace slices have one track for each thread which emitted an event
- Async userspace slices have one track for each "cookie" linking a set of async
  events

There are different types of tracks, depending on the type of event and the
context:

- Global tracks are not associated to any context and contain slices
- Thread tracks are associated to a single thread and contain slices
- Counter tracks are not associated to any context and contain counters
- CPU counter tracks are associated to a single CPU and contain counters

NOTE: The rows on the timeline in the Perfetto UI are also called "tracks", but
they don't map 1:1 to the tracks in Trace Processor.

### Scheduling

CPU scheduling data has its own tables and does not use tracks. The `sched`
table has one row for each interval of time where a thread was running on a CPU.
The most useful columns are `ts`, `dur`, `cpu`, `utid`, `end_state` and
`priority`.

For example, to see which threads were running on CPU 0:

```sql
SELECT ts, dur, utid
FROM sched
WHERE cpu = 0
LIMIT 10;
```

The `thread_state` table also tells you what a thread was doing when it _wasn't_
running, e.g. whether it was sleeping or waiting for a CPU.

To get the names of threads and processes as well, use the
`sched_with_thread_process` view from the `sched.with_context` module:

```sql
INCLUDE PERFETTO MODULE sched.with_context;

SELECT ts, dur, cpu, thread_name, process_name
FROM sched_with_thread_process
WHERE thread_name = 'RenderThread'
LIMIT 10;
```

### Stack sampling (CPU profiling)

Profilers like Linux perf, simpleperf, macOS Instruments and Chrome's CPU
profiler regularly sample the callstack of running code to show where CPU time
is spent.

The easiest way to query this data is with the `stacks.cpu_profiling` module,
which works for all of these sources. See the second example below.

The raw samples are in tables specific to each source (e.g. `perf_sample` and
`cpu_profile_stack_sample`). Each sample has a `callsite_id` which refers to a
row in `stack_profile_callsite`. This row has a `frame_id`, which refers to the
function in `stack_profile_frame`, and a `parent_id`, which refers to the
callsite row of its caller.

For example, to get the function which was running for each sample:

```sql
SELECT
  s.ts,
  s.utid,
  f.name AS function_name,
  m.name AS binary_name
FROM perf_sample AS s
JOIN stack_profile_callsite AS c ON s.callsite_id = c.id
JOIN stack_profile_frame AS f ON c.frame_id = f.id
JOIN stack_profile_mapping AS m ON f.mapping = m.id
LIMIT 10;
```

The `stacks.cpu_profiling` module has a `cpu_profiling_samples` table with the
samples from all sources and a `cpu_profiling_summary_tree` table which
aggregates them. In the latter, `self_count` is the number of samples where the
function itself was running and `cumulative_count` also includes the functions
it called:

```sql
INCLUDE PERFETTO MODULE stacks.cpu_profiling;

-- Unified samples across all CPU profiling data sources:
SELECT ts, thread_name, callsite_id
FROM cpu_profiling_samples
LIMIT 10;

-- Aggregated callstack tree with self and cumulative counts:
SELECT name, mapping_name, self_count, cumulative_count
FROM cpu_profiling_summary_tree
ORDER BY cumulative_count DESC
LIMIT 20;
```

### Heap profiling

Heap profiles record memory allocations and frees along with their callstacks.
They are useful for finding memory leaks and code which allocates a lot.

The data is in the `heap_profile_allocation` table. The most useful columns are
`ts`, `upid`, `callsite_id`, `count` and `size`. You can join `upid` with the
`process` table to get the pid and command line of the process.

```sql
SELECT ts, upid, size, count
FROM heap_profile_allocation
WHERE size > 0
ORDER BY size DESC
LIMIT 10;
```

As with CPU profiling, `callsite_id` refers to the callstack tables. To get the
function which made each allocation:

```sql
SELECT
  a.ts,
  a.size,
  f.name AS function_name,
  m.name AS binary_name
FROM heap_profile_allocation AS a
JOIN stack_profile_callsite AS c ON a.callsite_id = c.id
JOIN stack_profile_frame AS f ON c.frame_id = f.id
JOIN stack_profile_mapping AS m ON f.mapping = m.id
WHERE a.size > 0
LIMIT 10;
```

To aggregate over whole callstacks, use the
`android.memory.heap_profile.summary_tree` module:

```sql
INCLUDE PERFETTO MODULE android.memory.heap_profile.summary_tree;

SELECT name, mapping_name, self_size, cumulative_size
FROM android_heap_profile_summary_tree
ORDER BY cumulative_size DESC
LIMIT 20;
```

### Heap graph (heap dumps)

A heap graph is a snapshot of all the objects on a managed heap (e.g. Java on
Android) and the references between them. It is useful for finding out what is
keeping memory alive.

The main tables are:

- `heap_graph_object`: the objects, with their type, size and whether they are
  reachable.
- `heap_graph_reference`: the references between objects.
- `heap_graph_class`: the name, superclass and classloader of each class.

```sql
SELECT
  c.name AS class_name,
  SUM(o.self_size) AS total_size,
  COUNT() AS object_count
FROM heap_graph_object AS o
JOIN heap_graph_class AS c ON o.type_id = c.id
WHERE o.reachable
GROUP BY c.name
ORDER BY total_size DESC
LIMIT 10;
```

### Thread and process identifiers

Operating systems can reuse the ids of threads and processes (`tid` and `pid`),
so these might not be unique within a trace.

Because of this, Trace Processor assigns its own ids: `utid` (_unique_ tid) for
threads and `upid` (_unique_ pid) for processes. All tables use these to refer
to threads and processes.

### Timestamps

All `ts` (timestamp) and `dur` (duration) columns are in nanoseconds.

The Perfetto UI shows timestamps relative to the start of the trace by default,
but `ts` values in tables come directly from the trace's primary clock. On Linux
and Android, this is `CLOCK_BOOTTIME` (time since the device booted) by default,
so expect very large numbers. See
[Clock Synchronization](/docs/concepts/clock-sync.md) for how events from
different clocks are handled.

#### {#trace-relative-timestamps} Trace-relative timestamps

To get timestamps relative to the start of the trace, subtract `trace_start()`:

```sql
SELECT
  ts - trace_start() AS rel_ts,
  dur,
  name
FROM slice
LIMIT 10;
```

There are also `trace_end()` and `trace_dur()` functions. You don't need to
include a module to use any of these.

NOTE: Use the original `ts` column, not `ts - trace_start()`, for anything which
needs to find events on the timeline, such as [Debug Tracks](debug-tracks.md),
`SPAN_JOIN` or clickable slice links in the UI.

#### Formatting and converting timestamps

The `time.conversion` module has functions for converting nanoseconds to and
from other units, such as `time_to_ms`, `time_to_s` and `time_from_ms`. To format
a timestamp in the same way as the UI timeline (`HH:MM:SS mmm uuu nnn`), use
`to_timecode()`, which doesn't need a module:

```sql
INCLUDE PERFETTO MODULE time.conversion;

SELECT
  time_to_ms(ts - trace_start()) AS rel_ts_ms,
  to_timecode(ts - trace_start()) AS rel_timecode,
  time_to_ms(dur) AS dur_ms,
  name
FROM slice
LIMIT 10;
```

If the trace has snapshots of other clocks, you can also convert timestamps to
those clocks with `to_realtime(ts)`, `abs_time_str(ts)` (an ISO 8601 string) and
`to_monotonic(ts)`.

## Querying traces in the Perfetto UI

There are two ways to query a trace in the UI. The **Query (SQL)** tab lets you
write SQL. If you don't know what data is in your trace, or don't want to write
SQL, use the [Data Explorer](/docs/visualization/data-explorer.md) instead.

To use the Query tab:

1. Open a trace in the [Perfetto UI](https://ui.perfetto.dev/).

2. Click the **Query (SQL)** tab in the navigation bar (see image below).

   ![Query (SQL) Tab](/docs/images/perfettosql_query_tab.png)

   This opens an editor where you can write queries and see their results and
   your query history:

   ![Query UI](/docs/images/perfetto-sql-cli-description.png)

3. Enter your query and press Ctrl + Enter (or Cmd + Enter) to run it.

See the [Syntax guide](perfetto-sql-syntax.md) for how to write queries and the
[Standard Library](stdlib-docs.autogen) for the available tables, views and
functions. To show the results of a query on the timeline, use
[Debug Tracks](debug-tracks.md).

### Example: Executing a basic query

To see the first 10 slices in a trace, run:

```sql
SELECT ts, dur, name FROM slice LIMIT 10;
```

The results are shown below the query:

![Basic Query](/docs/images/perfetto-sql-basic-query.png)

### Adding Context to Slices

To get the thread or process which emitted a slice, use the
`slices.with_context` module:

```sql
INCLUDE PERFETTO MODULE slices.with_context;
```

This has three views. `thread_slice` has the slices from thread tracks, along
with their thread and process:

```sql
SELECT ts, dur, name, thread_name, process_name, tid, pid
FROM thread_slice
WHERE name = 'measure';
```

`process_slice` has the slices from process tracks, along with their process:

```sql
SELECT ts, dur, name, process_name, pid
FROM process_slice
WHERE name LIKE 'MyEvent%';
```

`thread_or_process_slice` has both:

```sql
SELECT ts, dur, name, thread_name, process_name
FROM thread_or_process_slice
WHERE dur > 1000000;
```

We recommend using these views for most slice queries.

#### Manual JOINs for more control

`thread_slice` joins `slice` with `thread_track`, `thread` and `process`. If you
need columns which aren't in the view, or there is no view for the table you are
using (e.g. counter tracks), you can write the joins yourself.

The `thread` and `process` tables have the name and system `tid` or `pid` for
each `utid` and `upid`:

```sql
SELECT tid, name
FROM thread
WHERE utid = 10;
```

To get the `upid`s of processes with a `mem.swap` counter greater than 1000:

```sql
SELECT upid
FROM counter
JOIN process_counter_track ON process_counter_track.id = counter.track_id
WHERE process_counter_track.name = 'mem.swap' AND value > 1000;
```

To join slices with their threads:

```sql
SELECT thread.name AS thread_name
FROM slice
JOIN thread_track ON slice.track_id = thread_track.id
JOIN thread USING(utid)
WHERE slice.name = 'measure'
GROUP BY thread_name;
```

## Best Practices

### Prefer stdlib views over manual JOINs

Use `thread_slice`, `process_slice`, `thread_or_process_slice` and
`sched_with_thread_process` where you can. They are shorter than writing the
joins yourself and harder to get wrong.

### Filter early

Put `WHERE` clauses, especially on `name`, as early in the query as possible so
that Trace Processor has fewer rows to process.

### Use LIMIT when exploring

If you haven't used a table before, look at a few rows first:

```sql
SELECT * FROM slice LIMIT 10;
```

### Timestamps are in nanoseconds

All `ts` and `dur` values are in nanoseconds and `ts` is not relative to the
start of the trace. Use `trace_start()` and the `time.conversion` module to make
them easier to read (see [Timestamps](#timestamps)):

```sql
INCLUDE PERFETTO MODULE time.conversion;

SELECT
  time_to_ms(ts - trace_start()) AS rel_ts_ms,
  name,
  time_to_ms(dur) AS dur_ms
FROM slice
WHERE dur > time_from_ms(10);
```

## Advanced Querying

PerfettoSQL also has functions and operators for things which are difficult to
do in normal SQL.

### Helper functions

#### Extract args

`EXTRACT_ARG` gets an argument of an event (e.g. a slice or counter) from the
`args` table, given its `arg_set_id` and the `key` of the argument.

For example, to get the `prev_comm` field of `sched_switch` events:

```sql
SELECT EXTRACT_ARG(arg_set_id, 'prev_comm')
FROM ftrace_event
WHERE name = 'sched_switch'
```

This is equivalent to:

```sql
SELECT
  (
    SELECT string_value
    FROM args
    WHERE key = 'prev_comm' AND args.arg_set_id = ftrace_event.arg_set_id
  )
FROM ftrace_event
WHERE name = 'sched_switch'
```

### Operator tables

Operator tables are implemented in C++ but can be used like any other table in a
query.

#### Span join

Span join computes the intersection of spans of time from two tables or views. A
span is a row with `ts` (timestamp) and `dur` (duration) columns.

You can also specify a _partition_ column. Only spans with the same value in
this column are intersected.

![Span join block diagram](/docs/images/span-join.png)

```sql
-- Get all the scheduling slices
CREATE VIEW sp_sched AS
SELECT ts, dur, cpu, utid
FROM sched;

-- Get all the cpu frequency slices
CREATE VIEW sp_frequency AS
SELECT
  ts,
  lead(ts) OVER (PARTITION BY track_id ORDER BY ts) - ts as dur,
  cpu,
  value as freq
FROM counter
JOIN cpu_counter_track ON counter.track_id = cpu_counter_track.id
WHERE cpu_counter_track.name = 'cpufreq';

-- Create the span joined table which combines cpu frequency with
-- scheduling slices.
CREATE VIRTUAL TABLE sched_with_frequency
USING SPAN_JOIN(sp_sched PARTITIONED cpu, sp_frequency PARTITIONED cpu);

-- This span joined table can be queried as normal and has the columns from both
-- tables.
SELECT ts, dur, cpu, utid, freq
FROM sched_with_frequency;
```

NOTE: A partition can be specified on neither, either or both tables. If
specified on both, the same column name has to be specified on each table.

WARNING: Spans from the same table and partition _cannot_ overlap. For
performance reasons, span join doesn't check for this and will silently produce
incorrect rows.

WARNING: Partitions must be integers. If you want to partition by a string
column, convert it to an integer with the `HASH` function.

Left and outer span joins work like left and outer joins in SQL:

```sql
-- Left table partitioned + right table unpartitioned.
CREATE VIRTUAL TABLE left_join
USING SPAN_LEFT_JOIN(table_a PARTITIONED a, table_b);

-- Both tables unpartitioned.
CREATE VIRTUAL TABLE outer_join
USING SPAN_OUTER_JOIN(table_x, table_y);
```

NOTE: If the partitioned table is empty and is either part of an outer join or
on the right side of a left join, _no_ slices will be emitted, even if the other
table is not empty.

#### Ancestor slice

Given a slice, `ancestor_slice` returns all slices on the same track that are
direct parents above it (i.e. all slices found by following the `parent_id`
chain up to the root at depth 0).

```
+----------------------------+  depth 0  \
| A (id=1)                   |            |
| +------------+ +--------+  |            | ancestor_slice(4)
| | B (id=2)   | | D      |  |  depth 1   > returns A, B
| | +--------+ | |        |  |            |
| | |C (id=4)| | |        |  |  depth 2  /
| | +--------+ | |        |  |
| +------------+ +--------+  |
+----------------------------+
```

The returned format is the same as the
[slice table](/docs/analysis/sql-tables.autogen#slice).

For example, the following finds the top-level slice for each slice of interest:

```sql
CREATE VIEW interesting_slices AS
SELECT id, ts, dur, track_id
FROM slice WHERE name LIKE "%interesting slice name%";

SELECT
  *
FROM
  interesting_slices LEFT JOIN
  ancestor_slice(interesting_slices.id) AS ancestor ON ancestor.depth = 0
```

TIP: To check if one slice is an ancestor of another without fetching all
ancestors, use the `slice_is_ancestor(ancestor_id, descendant_id)` function
which is available without any imports.

#### Descendant slice

Given a slice, `descendant_slice` returns all slices on the same track that are
nested under it (i.e. all slices at a greater depth within the same time range).

```
+----------------------------+  depth 0
| A (id=1)                   |
| +------------+ +--------+  |           \
| | B (id=2)   | | D      |  |  depth 1   |
| | +--------+ | | +----+ |  |            | descendant_slice(1)
| | |C (id=4)| | | | E  | |  |  depth 2   > returns B, C, D, E
| | +--------+ | | +----+ |  |            |
| +------------+ +--------+  |           /
+----------------------------+
```

The returned format is the same as the
[slice table](/docs/analysis/sql-tables.autogen#slice).

For example, the following finds the number of slices under each slice of
interest:

```sql
CREATE VIEW interesting_slices AS
SELECT id, ts, dur, track_id
FROM slice WHERE name LIKE "%interesting slice name%";

SELECT
  interesting_slices.*,
  (
    SELECT COUNT(*)
    FROM descendant_slice(interesting_slices.id)
  ) AS total_descendants
FROM interesting_slices
```

#### Connected/Following/Preceding flows

These functions take the id of a slice and return the rows of the
[flow table](/docs/analysis/sql-tables.autogen#flow) which are connected to it,
either directly or through other slices:

- `FOLLOWING_FLOW(slice_id)` follows flows forwards. It starts with the flows
  going out of the slice or any of its descendants, then does the same for each
  slice those flows lead to, and so on.
- `PRECEDING_FLOW(slice_id)` follows flows backwards. It starts with the flows
  coming into the slice or any of its ancestors, then does the same for each
  slice those flows came from, and so on.
- `DIRECTLY_CONNECTED_FLOW(slice_id)` follows flows in both directions, but
  doesn't look at ancestors or descendants.

For example, to count the flows following each slice:

```sql
--number of following flows for each slice
SELECT (SELECT COUNT(*) FROM FOLLOWING_FLOW(slice_id)) as following FROM slice;
```

## Next Steps

- [PerfettoSQL Syntax](perfetto-sql-syntax.md) covers what PerfettoSQL adds to
  normal SQL, such as creating functions, tables and views.
- [Standard Library](stdlib-docs.autogen) lists all the modules you can use.
- [Trace Processor (C++)](trace-processor.md) covers the interactive shell and
  the C++ library.
- [Trace Processor (Python)](trace-processor-python.md) covers the Python API.
