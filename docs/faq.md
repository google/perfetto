# Frequently Asked Questions

## How do I open trace in UI from command line?

When collecting traces from the command line, a convenient way to open traces
is to use the [open\_trace\_in\_ui script](/tools/open_trace_in_ui).

This can be used as follows:

```sh
curl -OL https://github.com/google/perfetto/raw/main/tools/open_trace_in_ui
chmod +x open_trace_in_ui
./open_trace_in_ui -i /path/to/trace
```

If you already have a Perfetto checkout, the first two steps can be skipped.
From the Perfetto root, run:

```sh
tools/open_trace_in_ui -i /path/to/trace
```

## {#why-does-perfetto-not-support-some-obscure-json-format-feature} Why does Perfetto not support \<some obscure JSON format feature\>?

The JSON trace format is considered a legacy trace format and is supported on a
best-effort basis. While we try our best to maintain compatibility with the
chrome://tracing UI and the [format spec](https://docs.google.com/document/d/1CvAClvFfyA5R-PhYUmn5OOQtYMH4h6I0nSsKchNAySU/preview#heading=h.nso4gcezn7n1)
in how events are parsed and displayed, this is not always possible.
This is especially the case for traces which are programmatically generated
outside of Chrome and depend on the implementation details of chrome://tracing.

If supporting a feature would introduce a misproportional amount of technical
debt, we generally make the choice not to support that feature. Users
are recommended to emit [TrackEvent](/docs/instrumentation/track-events.md)
instead, Perfetto's native trace format. See
[this guide](/docs/reference/synthetic-track-event.md) for how common JSON
events can be represented using
TrackEvent.

## How can I use Perfetto tooling without instrumenting my program?

A common problem is that users want to use Perfetto analysis and visualization
tooling but they don't want to instrument their program. This can be because
Perfetto is not a good fit for their use-case or because they may already have
an existing tracing system.

The recommended approach for this is to emit Perfetto's native TrackEvent proto
format. A reference guide for this is available
[here](/docs/reference/synthetic-track-event.md).


## My app has multiple processes. How can see all of them in the same trace?

Use the [Tracing SDK](/docs/instrumentation/tracing-sdk.md#system-mode) in
"system mode". All processes will connect to `traced` over a socket and traced
will emit one trace with all processes.

## Can I open several traces together, on one timeline?

Yes. In the UI, use "Open multiple trace files" (or select/drop several
files): a dialog lets you configure how they merge onto a shared timeline.
From the command line, pass a ZIP or TAR archive of the traces to
`trace_processor`. See
[Merging traces in the UI](/docs/visualization/merging-traces.md)
and [Merging traces from the command line](/docs/analysis/merging-traces.md).

## {#trace-relative-timestamps} Why are `ts` timestamps in SQL so large? How do I get trace-relative timestamps?

In Trace Processor SQL tables, `ts` values are raw nanosecond timestamps in the
trace's primary clock domain — typically `CLOCK_BOOTTIME` (time since device
boot) on Linux and Android — rather than starting at `0` like the Perfetto UI
timeline.

To compute timestamps relative to the start of the trace, subtract the
`trace_start()` prelude function:

```sql
SELECT ts - trace_start() AS rel_ts, dur, name
FROM slice
LIMIT 10;
```

See [Timestamps](/docs/analysis/perfetto-sql-getting-started.md#timestamps) for
more details, including formatting timecodes and converting units or clock
domains.
