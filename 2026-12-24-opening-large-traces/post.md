---
hidden: true
title: Three Ways to Open Large Traces (and Why You No Longer Have to Download Them)
author: @lalitm
summary: Opening a multi-gigabyte trace used to mean either downloading the whole file into a browser or running trace_processor on a beefy remote machine. Now there is a third option: exporting once with `trace_processor export perfetto` and loading tables lazily on demand—even in WebAssembly.
---

Every performance engineer eventually hits the same wall: someone hands you a
link to a 2 GB (or 10 GB) trace sitting on object storage or a lab machine, and
you just want to look at one slow track and click on three slices.

Historically, Perfetto gave you two ways to handle traces that were too large
for a normal browser tab. Both work well, and both have clear trade-offs. Now
there is a third way—one that lets you open gigabyte-scale traces by fetching
a few megabytes on demand, natively or right inside WebAssembly.

## The three ways to open a large trace

### 1. Download the trace and open it locally

The default workflow: pull the `.pftrace` (or JSON) file onto your machine and
either drag it into [ui.perfetto.dev](https://ui.perfetto.dev) or run a local
native accelerator:

```bash
curl -LO https://get.perfetto.dev/trace_processor
chmod +x ./trace_processor
./trace_processor server http /path/to/trace.pftrace
```

**When it works best:** traces up to a few hundred megabytes, or when you have
a fast connection and plenty of local RAM.

**Where it hurts:** over a 10 MB/s connection, downloading a 1 GB trace takes
~100 seconds before parsing even starts, and a 10 GB trace takes over 15
minutes—plus another 2–4× RAM expansion once parsed into in-memory tables.

### 2. Run `trace_processor` remotely on a big machine

Leave the trace on the remote workstation or server where it was captured, run
`trace_processor server http` there, and forward port `9001` over SSH:

```bash
ssh -L 9001:127.0.0.1:9001 big-workstation \
  "trace_processor server http /data/traces/huge.pftrace"
```

Then open [ui.perfetto.dev](https://ui.perfetto.dev) locally and accept the
external accelerator prompt.

**When it works best:** ad-hoc investigations on a raw trace that already lives
on a high-RAM server you have SSH access to.

**Where it hurts:** you need a live server process holding the entire parsed
trace in RAM for as long as you are looking at it. It doesn't work for static
traces archived in S3/GCS, CI artifacts, or bug attachments that anyone on the
team wants to click and open in a browser.

### 3. Export once with `trace_processor export perfetto`, then load lazily

The new third option splits *parsing* from *viewing*—without requiring a
long-lived server.

When a trace is captured (in CI, on a lab machine, or after your first parse),
export its parsed tables once with `trace_processor export perfetto`. Under the
hood, `export perfetto` now writes a tar archive containing
`perfetto_manifest.json` (with exact byte offsets for every table) followed by
one Zstd-compressed `.parquet` file per non-empty static table.

When Trace Processor opens that archive, it reads **only the manifest and the
Parquet footers**. No table data, no string dictionaries, and no nullability
bitmaps are decompressed or downloaded until a SQL query or UI track actually
touches them.

---

## Tutorial: Export once, open lazily

### Step 1: Export a parsed trace

Run `trace_processor export perfetto` on any trace Perfetto can parse:

```bash
trace_processor export perfetto -o parsed.tar trace.pftrace
```

Let's inspect what's inside `parsed.tar`:

```bash
tar -tf parsed.tar | head -n 10
```

```text
perfetto_manifest.json
__intrinsic_slice.parquet
__intrinsic_args.parquet
__intrinsic_track.parquet
__intrinsic_thread.parquet
__intrinsic_process.parquet
...
```

A few important properties of this archive:

- **`perfetto_manifest.json` comes first** (offset `0`) with every table's
  schema and row count—known upfront, so exports stream one table at a time
  with constant RAM and sequential readers see schemas before any table arrives.
- **`.perfetto_index.json` and `.perfetto_footer.json` sit at the end** of the
  tar: `.perfetto_footer.json` is always 1 block at `file_size - 2048` and
  points directly to `.perfetto_index.json`, which records the exact byte
  offset and size of `perfetto_manifest.json` and every `<table>.parquet`
  member. (Both start with `.`, so `TarTraceReader` skips them automatically.)
- **Only Perfetto-written archives are loaded back.** This is an internal,
  version-coupled format (`export perfetto`), not a general-purpose Parquet
  importer—standalone or third-party `.parquet` files are rejected. (If you
  want a stable, cross-version export for pandas, Polars, or DuckDB, use
  `trace_processor export arrow_zstd_tar`.)

### Step 2: Query it without decompressing untouched tables

You can pass `parsed.tar` straight to any `trace_processor` subcommand:

```bash
# Query directly from the CLI
trace_processor query parsed.tar \
  "SELECT name, count(*) AS cnt FROM slice GROUP BY name ORDER BY cnt DESC LIMIT 10"

# Or serve it to the Perfetto UI
trace_processor server http parsed.tar
```

When Trace Processor imports `parsed.tar`:

1. `perfetto_manifest.json` is validated against this build's table schemas.
2. Each `<table>.parquet` member is opened by reading only its Thrift footer
   and attached to the corresponding `Dataframe` with lazy chunk descriptors.
3. Your query touches only `slice.name`: only the 32,768-row groups of
   `slice.name` are Zstd-decompressed and interned into `StringPool`. Tables
   your query never mentions (`args`, `sched`, `raw`, `counter`, …) stay
   completely untouched.

### Step 3: Why it works over HTTP and in WebAssembly too

Because `.perfetto_footer.json` always lands at `file_size - 2048` and points
straight to `.perfetto_index.json`, a remote reader never downloads or scans
the tar file:

1. **1 Range GET** of the last `64 KB` reads `.perfetto_footer.json` and
   `.perfetto_index.json`, giving the exact `(offset, size)` of
   `perfetto_manifest.json` and every `<table>.parquet` member.
2. **1 Range GET per table** reads the trailing Thrift `FileMetaData` footer
   of each `.parquet` member.
3. **On-demand Range GETs** fetch only the 32,768-row groups a query actually
   reads, caching raw compressed frames locally on disk (an unlinked temp file
   on native POSIX, or an Origin Private File System `FileSystemSyncAccessHandle`
   in the browser).

And in WebAssembly, **no Asyncify and no `SharedArrayBuffer` / COOP+COEP
headers are needed**. Perfetto's WASM Trace Processor already runs inside a
dedicated Web Worker, where browsers expose synchronous `XMLHttpRequest`
(`Range: bytes=...`), synchronous `FileReaderSync` (for local files dropped
into the tab), and synchronous OPFS `FileSystemSyncAccessHandle`—all plugging
into the exact same C++ `RemoteByteSource` and `SpillBackend` interfaces as
native `pread`/`pwrite`.

---

## Why this is possible (the five tricks under the hood)

Making a 1 GB trace feel snappy over a 10 MB/s, 80 ms RTT connection without
rewriting SQLite or Perfetto's query operators came down to five things:

1. **32,768-row Parquet groups (`16 × 2,048` Dataframe chunks):** small enough
   that a single column chunk is ~50–200 KB compressed, large enough that Zstd
   and per-row-group string dictionaries compress well (and `StringPool` only
   interns strings from touched row groups).
2. **Lazy per-row-group validity bitmaps:** nullable columns like
   `args.int_value` and `args.string_value` store their definition levels
   inside each row group's `DATA_PAGE`, not in the file footer. Opening a
   25M-row `args` table downloads zero validity bytes upfront instead of > 6 MB.
3. **Persisted covering indexes with coalesced row-group fetches:** because
   `slice` is ordered by `ts`, a single track's slices are scattered across the
   whole file. Storing a narrow covering index on `slice(track_id, ts)`
   covering `(id, ts, dur, depth)` in row-group-major Parquet lets UI startup
   fetch all 4 covered columns of a row group in **1 Range GET** instead of 4.
4. **Zero-RTT sorted search & interval pruning:** sorted numeric columns store
   per-2,048-chunk first values in Parquet `key_value_metadata` so `SortedScan`
   and `SetIdEq` jump straight to the target chunk; tables with `(ts, dur)`
   store per-row-group `max(ts + dur)` so viewport queries skip irrelevant row
   groups even when root slices span hours.
5. **Zero changes to query operators:** lazy Parquet columns plug into
   `Dataframe`'s existing chunk-spilling layer (`ChunkSpillStore` /
   `SpillBackend`), so `DataframeScan`, `RangeReader`, `SortedScan`,
   `SliceMipmapOperator`, and SQLite all work unmodified.

## What it looks like on a 1 GB trace

In our 1 GB benchmark (`25M` slices across `500` tracks + `25M` nullable `args`
rows + covering index = **971 MB compressed on disk**), simulated over a
**10 MB/s + 80 ms RTT** link:

| User action | Downloaded | Range GETs | Simulated latency |
|---|---:|---:|---:|
| Open trace (footers only) | 1.5 MB (0.15%) | 3 | 386 ms |
| UI startup (open + 5 visible tracks = 250k slices) | 4.5 MB (0.45%) | 11 | **1.32 s** |
| Expand 1 collapsed track (50k slices) | 741 KB (0.07%) | 2 | **232 ms** |
| Click 1 slice (`name` + `args`) | 392 KB (0.04%) | 4 | **358 ms** |

Instead of downloading 971 MB (nearly two minutes on a 10 MB/s link), opening
the UI and inspecting tracks downloads **0.45% of the trace** in **1.32
seconds**.

## Which option should you pick?

| Workflow | Best choice |
|---|---|
| Small/medium local trace (< 500 MB) | Open directly in [ui.perfetto.dev](https://ui.perfetto.dev) |
| Huge raw trace already on a server you can SSH into | `trace_processor server http` remotely |
| Huge traces in CI / object storage / shared across a team | `trace_processor export perfetto` + lazy loading |

## Learn more

- [Visualising large traces](https://perfetto.dev/docs/visualization/large-traces)
- [Lazy loading with Perfetto exports](https://perfetto.dev/docs/visualization/remote-parquet-traces)
- [Perfetto export format reference](https://perfetto.dev/docs/reference/parquet-format)
