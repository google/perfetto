# Trace Processor command-line reference

`trace_processor` loads, queries, converts, enriches, and serves traces. The
native executable is built as `trace_processor_shell`; the downloadable
`trace_processor` wrapper runs it with the same command-line arguments.

For installation and your first queries, see
[Analyzing traces from the command line](/docs/getting-started/command-line-analysis.md).
For the C++ library, see [Trace Processor](/docs/analysis/trace-processor.md).

## Synopsis

```text
trace_processor <command> [flags] [positional args]
trace_processor <trace_file>
trace_processor help <command>
```

With a trace file and no command, the tool opens an interactive SQL shell.
`--help` prints top-level help; `<command> --help` and `help <command>` print
command-specific help, including the flags supported by that build.

The classic flat-flag interface (`-q`, `-Q`, `--httpd`, `--summary`,
`--run-metrics`, `-e`, `--stdiod`) remains supported. Use `--help-classic`
for its flags.

## {#global-flags} Global flags (apply to every subcommand)

These flags are accepted in addition to the subcommand-specific flags below
and behave the same across all subcommands:

- **Help and version:** `-h, --help`, `-v, --version`.
- **Progress:** `--no-progress` disables live progress output.
- **Quiet:** `--quiet` also suppresses routine status messages and summaries.
  Command results, warnings, and errors are still printed.
- **Trace ingestion:** `--full-sort`, `--no-ftrace-raw`,
  `--analyze-trace-proto-content`, `--crop-track-events`.
- **PerfettoSQL packages:** `--add-sql-package PATH[@PKG]`,
  `--override-sql-package PATH[@PKG]`, `--override-stdlib PATH`
  (requires `--dev`).
- **Metric extensions:** `--metric-extension DISK_PATH@VIRTUAL_PATH`.
- **Auxiliary file content:** `--register-files-dir PATH` exposes the
  contents of files under `PATH` to importers (e.g. ETM decoders).
- **Development:** `--dev`, `--dev-flag KEY=VALUE`, `--extra-checks`.
- **Metatracing:** `-m, --metatrace FILE`, `--metatrace-buffer-capacity N`,
  `--metatrace-categories CATEGORIES`. This produces a Perfetto trace of
  trace processor itself, which you can load back into the UI for
  performance debugging.

## Progress and color

Diagnostics go to stderr. Live progress and ANSI color are used only when
stderr is a terminal and `TERM` is not `dumb`. `--no-progress` disables live
progress; warnings and errors are unaffected.

Color can be overridden with the [FORCE_COLOR](https://force-color.org/) and
[NO_COLOR](https://no-color.org/) environment variables. A nonempty
`FORCE_COLOR` forces color on and takes precedence over a nonempty `NO_COLOR`,
which forces it off.

`--quiet` disables progress and drops routine status messages, timings, and
successful summaries. Command results such as SQL rows and converted traces,
warnings, and errors are unaffected.

## Debuginfod {#debuginfod}

With `--debuginfod`, native symbolization downloads debug files by build ID
from [debuginfod](https://sourceware.org/elfutils/Debuginfod.html) servers, so
local binaries are not required. It applies wherever native symbolization
runs: trace loading, `bundle`, `util symbolize`, and `convert profile`. It
needs `curl` and `llvm-symbolizer` on `PATH`. Remote sessions use the server's
configuration, so pass `--debuginfod` when starting the server.

| Flag | Meaning | Default |
| --- | --- | --- |
| `--debuginfod` | Enable cache lookup and downloads. | Disabled |
| `--debuginfod-urls URLS` | Whitespace-separated HTTP(S) server roots. | `DEBUGINFOD_URLS` |
| `--debuginfod-cache-path PATH` | Directory for downloaded files. | `DEBUGINFOD_CACHE_PATH`, else `$XDG_CACHE_HOME/debuginfod_client`, `~/.cache/debuginfod_client`, or `%LOCALAPPDATA%\debuginfod_client` |
| `--debuginfod-connect-timeout SECONDS` | Connection timeout per request. | `5` |
| `--debuginfod-stall-timeout SECONDS` | Abort a transfer that stays below one byte per second for this long. | `10` |

Setting URLs alone does not enable downloads; a configured `DEBUGINFOD_URLS`
without `--debuginfod` produces a warning when symbolization leaves frames
unresolved. Perfetto accepts `ima:enforcing` and `ima:ignore` tokens in the
URL list but does not perform IMA signature verification. A regular warning
is emitted when debuginfod is used with a server under `ima:enforcing`.

Local symbol paths and Breakpad files are searched first and only build IDs
that are still unresolved are fetched, from the cache and then from each
server in order. Downloaded files are checked against the requested build ID
and published to the cache atomically. There is no automatic eviction.
`DEBUGINFOD_URLS` and `LLVM_SYMBOLIZER_OPTS` are removed from the
`llvm-symbolizer` environment so it cannot download on its own. The summary
counts downloads, cache hits, build IDs no server had, and failed lookups, and
names servers that could not be reached; `--verbose` lists every server tried
for each mapping with the reason it did not help.

## {#subcommands} Commands

| Command | Purpose |
| --- | --- |
| [`query`](#subcommand-query) | Run SQL and print results. |
| [`interactive`](#subcommand-interactive) | Open a SQL prompt. |
| [`server`](#subcommand-server) | Serve traces over RPC or manage a session. |
| [`summarize`](#subcommand-summarize) | Compute trace summaries. |
| [`export`](#subcommand-export) | Export parsed trace data. |
| [`convert`](#subcommand-convert) | Convert a trace to another format. |
| [`bundle`](#subcommand-bundle) | Package a trace with symbols and deobfuscation data. |
| [`util`](#subcommand-util) | Run low-level trace utilities. |
| [`metrics`](#subcommand-metrics) | Run legacy v1 metrics. |

### {#subcommand-query} `query`: run SQL

`query` loads a trace, runs one or more `;`-separated SQL statements, prints
the results to stdout, and exits. SQL can be passed as an argument, read from
a file, or piped on stdin:

```bash
# Pass SQL as an argument.
trace_processor query trace.pftrace "SELECT ts, dur, name FROM slice LIMIT 5"

# Read SQL from a file.
trace_processor query -f queries.sql trace.pftrace

# Pipe SQL on stdin.
cat queries.sql | trace_processor query trace.pftrace
```

Each statement's result set is printed to stdout, and consecutive result sets
are separated by a single blank line. `--format` picks between
[CSV](#query-csv), the default, and [markdown](#query-markdown).
[Agent mode](#agent-mode) switches the default to markdown.

Flags:

- `--remote ADDR`: run against a warm session instead of loading a local
  trace; see [sessions](/docs/analysis/trace-processor.md#sessions). `ADDR` is a session name, a `*.sock` or
  absolute socket path, or `host:port`. No trace-file argument is passed in
  this mode.
- `-f, --query-file FILE`: read SQL from `FILE`; pass `-` to read from stdin.
- `-i, --interactive`: drop into the interactive REPL after the queries
  finish.
- `--perf-file FILE`: write trace-load and query timings to `FILE`.
- `--format FMT`: print results as `csv` (default) or `markdown`. Turns off
  automatic [agent mode](#agent-mode).
- `--agent`, `--no-agent`: force [agent mode](#agent-mode) on or off.
- `--max-rows N`, `--max-bytes N`, `--max-cell-width N`: limits on the rows,
  bytes and characters per cell printed for each result set; `0` means no
  limit. Their defaults and effect depend on the format, see below.
- `--structured-query-id ID` plus `--summary-spec FILE` _(advanced)_: run a
  single structured query by ID from one or more
  [TraceSummarySpec](/docs/analysis/trace-summary.md) files, instead of the SQL sources
  above.

#### {#query-csv} CSV output

CSV is the default format, meant for scripts. Every string value is quoted,
so the blank line between result sets is unambiguous.

CSV has no limits by default. If any `--max-*` flag is passed:

- Results over the row or byte limit are cut to their first rows.
- Cells over `--max-cell-width` characters are cut with a `…(+N chars)`
  marker.
- A note giving the row count is printed to stderr, so stdout stays valid
  CSV.

#### {#query-markdown} Markdown output

`--format markdown` prints each result set as a compact markdown table,
without alignment padding. NULL values print as `NULL`; `|` and line breaks
are escaped.

Markdown is meant to be read, so it is capped by default:

| Flag | Default | Effect |
| --- | --- | --- |
| `--max-rows` | 1000 | Larger results show only their first and last rows. |
| `--max-bytes` | 10000 | Same, for bytes of output. |
| `--max-cell-width` | 500 | Longer cells are cut with a `…(+N chars)` marker. |

A capped result shows at most 20 rows at each end, around a
`| … N rows omitted … |` row. Once a result is 100,000 rows past the cap, the
rest of it is not read. Pass `--max-rows 0 --max-bytes 0` to print every row.

A footer gives the row count for results which were capped, are empty or have
10 or more rows. For example: `(first 20 and last 20 of 5000 rows. ...)`. When
reading stopped early, the count is a lower bound.

#### {#agent-mode} Agent mode

Agent mode tunes `query` output for coding agents, which read output through
a pipe, can't scroll or ask for omitted data and pay for every token.

It turns on automatically when all of these hold:

- A coding-agent environment variable is set (see below).
- stdout is not a terminal.
- No `--format` was given: an explicit format is a deliberate choice, e.g. by
  a script parsing the output.

A one-line notice on stderr says when it turned on. `--agent` and
`--no-agent` force it on or off.

The environment variables checked are the same as DuckDB's:

| Variable | Set by |
| --- | --- |
| `AI_AGENT`, `AGENT` | Generic markers, e.g. Claude Code, Goose, Amp |
| `CLAUDECODE` | Claude Code |
| `CODEX_CI`, `CODEX_SANDBOX`, `CODEX_THREAD_ID` | Codex |
| `CURSOR_AGENT` | Cursor |
| `GEMINI_CLI` | Gemini CLI |
| `COPILOT_AGENT`, `COPILOT_CLI`, `COPILOT_AGENT_SESSION_ID` | GitHub Copilot |

In agent mode:

- Results default to markdown, with its
  [default limits](#query-markdown). Explicit `--format` and `--max-*` flags
  take precedence.
- Errors are printed to stderr as a single line of JSON. Only `error` is
  always present; see the example below.

```json
{"error":"no such column: foo","statement":2,"location":"query:1:8","traceback":"...","hint":"..."}
```

When a query fails with stdout redirected and agent mode was neither detected
nor declined, a one-line hint on stderr points at `--agent`. This lets agents
which don't set any of the variables above find it.

### {#subcommand-interactive} `interactive`: REPL

`interactive` opens the same interactive PerfettoSQL prompt described in the
[shell guide](/docs/analysis/trace-processor.md#shell). It is the default subcommand, so
`trace_processor trace.pftrace` and
`trace_processor interactive trace.pftrace` are equivalent. Results are
printed as aligned tables, a page at a time: press Enter for the next page or
`q` to stop.

### {#subcommand-server} `server`: HTTP, stdio, or unix RPC

`server` exposes trace processor over a remote-procedure-call protocol:

```bash
# HTTP server, used by ui.perfetto.dev. Listens on port 9001 by default.
trace_processor server http

# Pre-load a trace and serve it over HTTP.
trace_processor server http trace.pftrace

# stdio server: length-prefixed RPC for tooling that embeds
# trace_processor as a subprocess.
trace_processor server stdio

# Named unix-socket session: keeps the trace warm for repeated
# `query --remote <name>` calls (see the shell guide).
trace_processor server unix --name mysession --daemonize trace.pftrace

# Stop a unix session by name or socket path.
trace_processor server kill mysession
```

Flags:

- `--port PORT`: HTTP port (default 9001).
- `--ip-address IP`: HTTP bind address.
- `--additional-cors-origins O1,O2,...`: extra CORS-allowed origins on top
  of the defaults (`https://ui.perfetto.dev`, `http://localhost:10000`,
  `http://127.0.0.1:10000`).
- `--name NAME`: session name for unix mode (default: auto-generated).
- `--path PATH`: explicit socket path for unix mode (mutually exclusive
  with `--name`).
- `--daemonize`: detach into the background (unix mode, POSIX only).
- `--idle-timeout auto|DUR`: reap the server after this much inactivity
  (e.g. `30m`, `90s`); `auto` means 30 minutes for unix and never for
  http, `0`/`never` disables.
- `--idle-start auto|orphaned|last-query`: when the idle clock applies
  (default `auto`: owner-aware).

The trace file is optional in `http` and `unix` modes; clients can also
load traces remotely. The most common client is the Perfetto UI, which
auto-detects a local server and offloads trace parsing to it. See
[Visualising large traces](/docs/visualization/large-traces.md) for the
end-user flow, or
[trace_processor.proto](/protos/perfetto/trace_processor/trace_processor.proto)
for the RPC wire schema.

### {#subcommand-summarize} `summarize`: compute trace summaries

`summarize` computes a [trace summary](/docs/analysis/trace-summary.md). Pass the trace
file first, then any spec files; select built-in v2 metrics with
`--metrics-v2`:

```bash
# Run every available v2 metric.
trace_processor summarize --metrics-v2 all trace.pftrace

# Run two specific metrics defined in spec.textproto.
trace_processor summarize \
  --metrics-v2 startup_metric,memory_metric \
  trace.pftrace spec.textproto
```

Flags:

- `--metrics-v2 IDS`: comma-separated metric ids, or the literal `all`.
- `--metadata-query ID`: query id used to populate the summary's
  `metadata` field.
- `--format text|binary`: output format for the `TraceSummary` proto
  (default `text`).
- `--post-query FILE`: run this SQL file after summarization. When set, the
  summary proto is not printed; the SQL output is printed instead.
- `--perf-file FILE`: write load/query timings to `FILE`.
- `-i, --interactive`: drop into the REPL after summarization finishes.

Spec files are detected as binary or text by extension (`.pb` for binary,
`.textproto` for text), with content sniffing as a fallback.

### {#subcommand-export} `export`: write trace data to a file

`export` writes the parsed trace data to a file. The format is the first
positional argument, the output path is given with `-o`:

```bash
# Version-coupled archive, loadable by the same version of trace processor.
trace_processor export perfetto -o archive.tar trace.pftrace

# Static tables as standard Arrow files in a tar.
trace_processor export arrow_tar -o tables.tar trace.pftrace

# The same, with zstd-compressed Arrow buffers.
trace_processor export arrow_zstd_tar -o tables_zstd.tar trace.pftrace

# Static tables and views as a SQLite database.
trace_processor export sqlite -o trace.db trace.pftrace
```

Formats:

- **`perfetto`**: a version-coupled archive (`perfetto_manifest.json` plus one
  Zstd-compressed Parquet file per non-empty static table). A fresh trace
  processor instance from the same version loads it back lazily without
  re-parsing or reading untouched columns; a different version may load it, but
  this is not guaranteed. The only format that can be reloaded (standalone or
  third-party Parquet files are rejected). See
  [Lazy loading with Perfetto exports](/docs/visualization/remote-parquet-traces.md)
  and [Perfetto export format](/docs/reference/parquet-format.md).
- **`arrow_tar`**: a tar of standard [Apache Arrow](https://arrow.apache.org/)
  files, one per statically registered table, including empty tables and
  implicit ID columns. Stable and forwards-compatible across versions, for
  external consumers (e.g. pandas, Polars, pyarrow). Cannot be loaded back
  into trace processor.
- **`arrow_zstd_tar`**: the same as `arrow_tar`, with every Arrow buffer
  compressed with zstd using Arrow's standard buffer compression, typically
  4-6x smaller. pyarrow, pandas, Polars and DuckDB read it directly; Apache
  Arrow JS needs a zstd codec registered first. Requires a build of trace
  processor with zstd support, which the prebuilt binaries have.
- **`sqlite`**: the statically registered tables plus the trace's views, as
  a SQLite database readable by any SQLite tool.

Flags:

- `-o, --output FILE`: output file path (required).

All formats export the statically registered tables; only `sqlite` also
includes views. Runtime tables created during the session (e.g.
`CREATE PERFETTO TABLE`) are not exported. Exports stream to disk, so memory
use stays bounded for large traces. For task-oriented recipes, see
[Export trace data](/docs/getting-started/command-line-analysis.md#export-trace-data).

### {#subcommand-convert} `convert`: change trace format

```text
trace_processor convert <format> [flags] [input] [output]
```

Formats are `systrace`, `json`, `ctrace`, `text`, `profile`, and `firefox`.
Omitted input and output paths use stdin and stdout. For `profile`, use
`--output-dir` instead of an output-file argument. Run `help convert` for
format-specific options.

### {#subcommand-util} `util`: low-level trace utilities

```text
trace_processor util <utility> [flags] [positional args]
```

Utilities are `merge`, `symbolize`, `deobfuscate`, `decompress_packets`, and
`text_to_binary`. Run `help util` for their arguments. See the
[merging guide](/docs/analysis/merging-traces.md) and
[symbolization guide](/docs/learning-more/symbolization.md) for workflows.

### {#subcommand-metrics} `metrics`: legacy v1 metrics

Runs v1 metrics. For new workflows, use `summarize --metrics-v2`. Run
`help metrics` for supported flags, and see
[Trace-based metrics](/docs/analysis/metrics.md) for the legacy workflow.

### {#subcommand-bundle} `bundle`: enrich a trace

#### Synopsis

```text
trace_processor bundle [options] <input> <output>
```

Produces an enriched trace containing the input trace, native symbol packets,
and Java/Kotlin deobfuscation packets in a TAR archive. The Perfetto UI and
Trace Processor can open this archive directly.

For prerequisites and worked examples, see the
[symbolization guide](/docs/learning-more/symbolization.md#option-1-traceconv-bundle).
Run `trace_processor help bundle` for the complete list of accepted flags,
including common Trace Processor options.

#### Arguments

| Argument | Meaning |
| --- | --- |
| `input` | Existing regular trace file. Stdin is not supported. |
| `output` | Destination file path. Stdout is not supported. Its parent directory must exist and be writable. |

Input and output must refer to different files, including through hard links.
An existing output must be a regular file. Output symlinks are rejected; specify
the target path directly.

#### Options

- `--symbol-paths PATH1,PATH2,...`: additional directories to search for native
  symbols (in addition to the auto-discovered ones).
- `--no-auto-symbol-paths`: disable auto-discovery of native symbol paths.
  `--symbol-paths` and `PERFETTO_BINARY_PATH` remain active.
- `--proguard-map [pkg=]PATH`: additional ProGuard/R8 `mapping.txt` to apply for
  Java/Kotlin deobfuscation. Repeat the flag for multiple maps. The optional
  `pkg=` prefix scopes a map to a specific Java package.
- `--no-auto-proguard-maps`: disable auto-discovery of ProGuard/R8 mapping files
  (e.g. the standard Android Gradle layout). Only maps given via
  `--proguard-map` are applied.
- `--verbose`: print every path tried and every library looked up &mdash; useful
  when debugging "could not find" errors.

#### {#symbol-paths} Native symbol paths

A symbol path is a directory containing native binaries with symbols, separate
native debug files, or Breakpad symbol files. It is not a source-code directory
or a ProGuard/R8 mapping file. Native binaries must match the build IDs recorded
in the trace; rebuilding the same source does not necessarily produce a match.

`bundle` recursively indexes native binaries under the configured directories
and matches them by build ID. Their directory layout and filenames need not
match the paths recorded in the trace. For Breakpad, each configured directory
is searched for `<build-id>.breakpad` (the build ID encoded as lowercase hex).

The directory list is assembled from:

1. The comma-separated `--symbol-paths` argument.
2. `PERFETTO_BINARY_PATH`, separated by `:` on POSIX or `;` on Windows.
3. Automatically discovered directories, unless `--no-auto-symbol-paths` is set.

Automatic directories are added in this order, when they exist:

| Directory | Source |
| --- | --- |
| `/usr/lib/debug` | System debug files. |
| `$HOME/.debug` | Per-user debug files. |
| `$ANDROID_PRODUCT_OUT/symbols` | AOSP build output. |
| `./app/build/intermediates/cmake` | Gradle CMake output, relative to the working directory. |
| `./app/build/intermediates/merged_native_libs` | Gradle native libraries, relative to the working directory. |
| `./.build-id` | Local build-ID directory, relative to the working directory. |

With automatic discovery enabled, absolute Unix-style binary paths recorded in
`stack_profile_mapping` are also considered as individual files on the host.
`--no-auto-symbol-paths` disables both these files and the automatic directories;
it does not disable `PERFETTO_BINARY_PATH`.

The order above describes how paths are collected, not a guaranteed preference
between duplicate copies of the same build ID during recursive indexing. Prefer
directories containing the matching unstripped or debug binaries rather than
mixing stripped and unstripped copies. Use `--verbose` to inspect lookup details.

#### Symbolization results

The summary reports how many frame records were resolved and how many remain
unresolved. Unresolved frames are grouped by cause, with the affected mappings
named under each group: binaries that were not found, binaries found without a
symbol for the address, kernel frames without vmlinux, mappings without a build
ID, and anonymous or JIT memory. Each cause gets one hint. A frame counts as
resolved only when a symbol source returns a usable function name. The first
source to resolve an address wins; later sources are only asked about addresses
that are still unresolved. `--verbose` lists every mapping with its build ID,
the symbol file used, and each path searched with the reason it was rejected.

#### Output replacement and cleanup

The command writes a temporary file beside the destination. It replaces the
destination only after successfully writing and flushing the complete bundle.
An existing output is preserved if reading, enrichment, or writing fails.

Ordinary failures remove the temporary file on cleanup. Abrupt termination,
including Ctrl-C, or a cleanup failure can leave a sibling file named
`<output>.tmp.<uuid>`. Cleanup is best effort; incomplete data is never published
as the destination. A leftover temporary file can be deleted once the process
has stopped.

#### Exit status

A successfully written bundle exits with status 0, including when some symbols
are unavailable. The symbolization summary reports missing symbols. Invalid
arguments and failures to produce the bundle exit with a nonzero status.
