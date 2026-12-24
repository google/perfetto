---
hidden: true
title: Three Ways to Open Large Traces (and Why You No Longer Have to Download Them)
author: @lalitm
summary: Opening a multi-gigabyte trace used to mean either downloading the whole file into a browser or running trace_processor on a beefy remote machine. Now there is a third option: exporting once with `trace_processor export perfetto` and loading tables lazily over HTTP—even in WebAssembly.
cover: cover.png
---

Every performance engineer eventually hits the same wall: someone hands you a
link to a multi-gigabyte trace sitting in object storage or a CI artifact, and
you just want to look at one slow track and click on three slices.

Historically, Perfetto gave you two ways to handle traces that were too large
for a normal browser tab. Both work well, and both have clear trade-offs. Now
there is a third way—one that lets you open gigabyte-scale traces straight from
a URL by fetching only a few megabytes on demand, natively or right inside the
browser.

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

**Where it hurts:** downloading gigabytes takes a long time before parsing even
starts, and parsing expands the trace by another 2–4× in memory.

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
export its parsed tables once with `trace_processor export perfetto` and upload
the archive to object storage or any static HTTP server. Under the hood,
`export perfetto` writes a self-contained tar archive containing a manifest, one
Zstd-compressed `.parquet` file per non-empty table, and a small index at the
end of the file.

When Trace Processor opens that URL later, it reads **only the index and table
footers**. No table data, string dictionaries, or nullability bitmaps are
downloaded or decompressed until a SQL query or UI track actually touches them.

---

## Tutorial: Export once, query and open remotely

### Step 1: Export a parsed trace

Where the trace is captured (in CI, on a lab host, or on your workstation),
export it once with `trace_processor export perfetto`:

```bash
trace_processor export perfetto -o parsed.tar trace.pftrace
```

Inside `parsed.tar` you will find a manifest followed by one `.parquet` file per
non-empty table:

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

A couple of things to know about this archive:

- **Built for remote random access:** `perfetto_manifest.json` sits at the front
  with every table's schema and row count, while a tiny index and footer at the
  end of the tar let remote readers jump straight to any table without scanning
  the archive.
- **Perfetto-internal format:** `export perfetto` is version-coupled and only
  loads archives written by Perfetto itself; standalone or third-party
  `.parquet` files are rejected. If you want a stable, cross-version export for
  pandas, Polars, or DuckDB, use `trace_processor export arrow_zstd_tar`
  instead.

### Step 2: Upload it to object storage or any HTTP server

Host `parsed.tar` anywhere that supports standard HTTP `Range` requests—Amazon
S3, Google Cloud Storage, a CI artifact store, or a static web server:

```bash
gsutil cp parsed.tar gs://my-bucket/traces/parsed.tar
# or: aws s3 cp parsed.tar s3://my-bucket/traces/parsed.tar
```

To open the URL directly in `ui.perfetto.dev`, make sure the server serves over
HTTPS and allows cross-origin `Range` requests from the UI
(`Access-Control-Allow-Origin: https://ui.perfetto.dev` and
`Access-Control-Allow-Headers: Range`).

### Step 3: Open it in the browser or query it from the CLI—without downloading it

**In the Perfetto UI:** share or open a direct link to the hosted archive:

```text
https://ui.perfetto.dev/#!/?url=https://storage.example.com/traces/parsed.tar
```

Perfetto's WebAssembly engine runs inside a dedicated Web Worker in the browser.
When you open the link, it issues a few small HTTP `Range` requests to fetch the
archive index and table footers—never the whole file. As you scroll, expand
tracks, or click slices, it fetches only the compressed chunks needed for that
view and caches them in the browser's Origin Private File System. No remote
`trace_processor` server required.

**From the command line:** pass the exact same URL straight to `trace_processor`:

```bash
# Query the remote archive directly without downloading untouched tables
trace_processor query "https://storage.example.com/traces/parsed.tar" \
  "SELECT name, count(*) AS cnt FROM slice GROUP BY name ORDER BY cnt DESC LIMIT 10"

# Or serve the remote archive through a local native accelerator
trace_processor server http "https://storage.example.com/traces/parsed.tar"
```

In the query above, only the `slice.name` chunks are fetched and decompressed;
untouched tables (`args`, `sched`, `raw`, `counter`, …) are never downloaded.
Fetched chunks are cached in a local temp file so follow-up queries stay fast.
(Passing a local `parsed.tar` path works the exact same way.)

---

## Why this works

Four design choices make lazy loading fast without adding complexity for users:

1. **Small compressed column chunks:** Each table is split into 32,768-row
   Zstd-compressed groups with per-group string dictionaries and null tracking.
   Opening a trace reads no column data, strings, or null bitmaps—only the
   archive index and table footers.
2. **Track indexes for interleaved timelines:** Because `slice` is ordered by
   timestamp, a single track's slices are scattered across the entire file.
   Persisted track indexes let the UI fetch just the visible tracks, reading a
   track's columns together in a single request instead of scanning the whole
   trace.
3. **Fast time-window and point lookups:** Compact min/max bounds and chunk
   markers stored in table footers let queries jump directly to the relevant
   chunk for a time range or slice click without extra round trips.
4. **Local caching and bounded memory:** Fetched chunks are cached locally so
   panning and re-querying stay snappy, while unused chunks can be evicted so
   memory stays bounded even on multi-gigabyte traces.

## How much data does it actually transfer?

Instead of downloading the entire trace up front, the amount of data read scales
with what you inspect. On a ~1 GB exported trace (25 million slices across 500
tracks and 25 million `args` rows):

| User action | Data read | Share of trace |
|---|---:|---:|
| Open trace (metadata only) | ~1.5 MB | < 0.2% |
| Initial UI view (open + 5 visible tracks) | ~4.5 MB | < 0.5% |
| Expand a collapsed track | ~740 KB | < 0.1% |
| Click a slice (`name` + `args`) | ~390 KB | < 0.05% |

Instead of pulling down a full gigabyte before seeing the first track, opening
the trace and inspecting tracks transfers well under 1% of the file.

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
