# Cookbook: Analyzing Traces from the Command Line

This page shows how to use `trace_processor` from a shell to query, merge,
export and convert traces. It only covers the common cases. See the
[Trace Processor reference](/docs/reference/trace-processor-cli.md) for all the
subcommands and flags.

## Get the binary

```bash
curl -LO https://get.perfetto.dev/trace_processor
chmod +x ./trace_processor
```

This is a small Python script which downloads and caches the native binary for
your platform the first time you run it. For Windows and other ways to install
it, see the [Trace Processor docs](/docs/analysis/trace-processor.md#shell).

## Run a query

`query` loads a trace, runs one or more SQL statements separated by `;` and
prints the results as CSV, with a blank line between result sets:

```bash
# Inline SQL.
trace_processor query trace.pftrace "SELECT ts, dur, name FROM slice LIMIT 5"

# From a file (`-f -` for stdin): the natural form for scripts.
trace_processor query -f queries.sql trace.pftrace
```

You can also pass an `http(s)://` URL or a Perfetto UI share link
(`https://ui.perfetto.dev/#!/?s=<hash>`) instead of a file. The trace is
downloaded and cached in `~/.cache/perfetto/`.

## Iterate without re-parsing: sessions

Every time you run `query`, it parses the trace from scratch, which can take
tens of seconds for large traces. If you want to run several queries on the same
trace, load it into a background session and use `--remote` to query that:

```bash
# 1. Load the trace into a background session (once per trace).
trace_processor server unix --name mysession --daemonize trace.pftrace

# 2. Query the warm session: no trace path, no reparse.
trace_processor query --remote mysession \
  "SELECT ts, dur, name FROM slice LIMIT 10"

# 3. Stop the session when you're done with the trace.
trace_processor server kill mysession
```

Tables and modules persist for the lifetime of the session: if you run
`CREATE PERFETTO TABLE` or `INCLUDE PERFETTO MODULE` in one command, later
commands can use the result. Sessions shut down after being idle for 30 minutes.

Flags which affect how the trace is loaded, such as `--full-sort` or
`--add-sql-package`, need to be passed to `server unix`. `query --remote`
rejects them.

`--remote` also works with `interactive` and `summarize`.

See the [reference](/docs/reference/trace-processor-cli.md#subcommand-server)
for how to name sessions, choose the socket path and change the idle timeout.

## Merge traces

You can combine several trace files and analyze them as one, e.g. traces from
two devices, or a system trace and an in-process trace. If Perfetto can already
relate the clocks in the traces, you don't need any configuration:

```bash
trace_processor util merge -o merged.tar trace1.pftrace trace2.pftrace
trace_processor query merged.tar "SELECT count(*) FROM slice"
```

`util merge` writes a TAR file which Trace Processor opens as a single trace. It
also checks the result and warns you if the traces don't merge cleanly. Pass
`--strict` to make this an error, e.g. in CI.

Trace Processor can open any ZIP or TAR of trace files, so if you don't have
`trace_processor` available where you create the archive, you can use
`tar cf merged.tar trace1.pftrace trace2.pftrace`.

Don't merge traces by concatenating them with `cat`.
[Trace merging](/docs/concepts/merging-traces.md) explains why this doesn't
work.

If you need to keep data from different devices separate, align clocks which
aren't synchronized or name the machines, write a trace manifest and pass it
with `--manifest manifest.json`, or add it to the archive yourself. See
[Merging traces from the command line](/docs/analysis/merging-traces.md) for how
to do this and how to check that every event was placed correctly.

## Export trace data

`export` writes the parsed trace data to a file in one of these formats:

```bash
trace_processor export perfetto -o archive.tar trace.pftrace
trace_processor export arrow_tar -o tables.tar trace.pftrace
trace_processor export arrow_zstd_tar -o tables_zstd.tar trace.pftrace
trace_processor export sqlite -o trace.db trace.pftrace
```

- `perfetto` is an archive of the static tables. This is the only format which
  Trace Processor can load again, and it is only guaranteed to work with the
  same version of Trace Processor which wrote it.
- `arrow_tar` is a tar with one [Apache Arrow](https://arrow.apache.org/) file
  per static table, for use with pandas, Polars or pyarrow. The format is stable
  across Trace Processor versions.
- `arrow_zstd_tar` is the same as `arrow_tar` but compressed with zstd, which
  typically makes it 4-6x smaller. pyarrow, pandas, Polars and DuckDB can read
  it directly, but Apache Arrow JS needs a zstd codec. If you build Trace Processor
  yourself, it needs to have zstd support.
- `sqlite` is a SQLite database with the static tables and the trace's views.

Tables you create yourself, e.g. with `CREATE PERFETTO TABLE`, are not exported
in any of these formats. See the
[Trace Processor reference](/docs/reference/trace-processor-cli.md#subcommand-export)
for more details.

## Convert to another trace format

`convert` uses the traceconv tool to convert a Perfetto trace to other formats,
such as pprof or the Chrome JSON format used by chrome://tracing and other
Catapult tools:

```bash
trace_processor convert json trace.pftrace trace.json
trace_processor convert text trace.pftrace trace.txt
```

Run `trace_processor convert --help` for the list of formats, and see
[Converting from Perfetto](/docs/quickstart/traceconv.md) for more about
traceconv. If you want the parsed tables rather than the trace itself, use
[`export`](#export-trace-data).

## Next steps

- [Getting started with PerfettoSQL](/docs/analysis/perfetto-sql-getting-started.md)
  if you are new to writing queries.
- [Batch Trace Processor](/docs/analysis/batch-trace-processor.md) for querying
  many traces from Python.
- [Trace Processor reference](/docs/reference/trace-processor-cli.md) for all
  subcommands and flags.
