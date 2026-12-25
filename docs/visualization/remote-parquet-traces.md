# Lazy loading with Perfetto exports

NOTE: `trace_processor export perfetto` is an experimental, version-coupled
internal format. Trace Processor only loads Parquet archives written by Perfetto
itself; standalone or third-party `.parquet` files are rejected. For stable,
cross-version interchange with external tools (pandas, Polars, DuckDB), use
`export arrow_tar` or `export arrow_zstd_tar`.

Normally, opening a multi-gigabyte trace means downloading the entire file,
parsing every packet, and holding all of its tables in memory. Over a slow
connection or inside a browser tab's memory limit, that makes large traces slow
or impossible to open.

`trace_processor export perfetto` separates parsing from viewing. You parse a
trace once and export it into an archive of compressed Parquet tables, then
upload that archive to object storage or any static HTTP server. When you open
or query the URL later—in the Perfetto UI or from the CLI—Trace Processor reads
only lightweight metadata upfront and fetches table chunks lazily over HTTP
`Range` requests as queries and tracks ask for them.

For the archive and file layout specification, see
[Perfetto export format](/docs/reference/parquet-format.md).

## Tutorial: Export once, query and open remotely

### Step 1: Export a parsed trace

Where the trace is captured (for example in CI or on a lab machine), parse it
once and export it using the `perfetto` format:

```bash
trace_processor export perfetto -o parsed.tar trace.pftrace
```

This writes a tar archive containing `perfetto_manifest.json`, one compressed
`.parquet` file for each non-empty table (such as `__intrinsic_slice.parquet`,
`__intrinsic_args.parquet`, and `__intrinsic_thread.parquet`), and a small index
at the end of the file so remote readers can jump straight to any table.
Session-only tables such as `__intrinsic_trace_file` and `__intrinsic_stats`
are omitted.

### Step 2: Host the archive on HTTP or object storage

Upload `parsed.tar` anywhere that supports standard HTTP `Range` requests—such
as Amazon S3, Google Cloud Storage, a CI artifact store, or a static web server:

```bash
# Example: upload to cloud object storage
gsutil cp parsed.tar gs://my-bucket/traces/parsed.tar
# or: aws s3 cp parsed.tar s3://my-bucket/traces/parsed.tar
```

To open the URL directly in `ui.perfetto.dev`, the server must serve over HTTPS,
support `Range` requests, and allow cross-origin requests from the Perfetto UI
(`Access-Control-Allow-Origin: https://ui.perfetto.dev` and
`Access-Control-Allow-Headers: Range`).

### Step 3: Open in the browser or query remotely

You can now inspect the trace without downloading it.

**Open directly in the Perfetto UI:** pass the archive URL via
[deep linking](/docs/visualization/deep-linking-to-perfetto-ui.md):

```text
https://ui.perfetto.dev/#!/?url=https://storage.example.com/traces/parsed.tar
```

Perfetto's WebAssembly engine fetches only the trailing index and table footers
when opening the tab. As you pan, zoom, expand tracks, or click slices, it
fetches only the compressed chunks needed for that view.

**Query directly from the command line:** pass the URL straight to
`trace_processor`:

```bash
# Run SQL against the remote archive without downloading untouched tables
trace_processor query "https://storage.example.com/traces/parsed.tar" \
  "SELECT name, count(*) FROM slice GROUP BY name ORDER BY 2 DESC LIMIT 10"

# Or serve the remote archive through a local native accelerator
trace_processor server http "https://storage.example.com/traces/parsed.tar"
```

In the query above, only the `slice.name` chunks are fetched and decompressed;
untouched columns and tables (`args`, `sched`, `counter`, and so on) are never
downloaded.

Passing a local file path (`trace_processor query parsed.tar ...`) works the
exact same way—skipping parsing and reading only the chunks your query touches
from disk.

### Opening private traces from an authenticated dashboard

If your traces live behind authentication (such as a private S3/GCS bucket or CI
dashboard), you can open them in `ui.perfetto.dev` via `postMessage` by passing
a short-lived signed `remoteUrl` instead of downloading an `ArrayBuffer`:

```js
perfettoWindow.postMessage({
  perfetto: {
    title: 'CI Run #1234',
    remoteUrl: 'https://storage.example.com/parsed.tar?sig=...',
    expiresAt: Date.now() + 3600_000, // optional
    refreshUrl: 'https://dashboard.example.com/perfetto-refresh?id=1234', // optional
  },
}, 'https://ui.perfetto.dev');
```

When a signed URL expires during a long session, Perfetto refreshes it via
`refreshUrl` without requiring the original dashboard tab to stay open:

- On same-site deployments (or when credentials are allowed), Perfetto fetches a
  fresh signed URL from `refreshUrl` silently in the background.
- Across origins where third-party cookies are blocked, Perfetto prompts with a
  one-click **Reconnect** button that opens a brief popup to `refreshUrl`,
  mints a new signed URL using your existing login session, closes itself, and
  replays the query automatically.

## How it works

A few design choices keep both data transfer and memory usage small:

- **Compressed columnar chunks loaded on demand.** Each table is split into
  Zstd-compressed 65,536-row groups with per-group string dictionaries and
  nullability tracking. Opening a trace downloads no column data, strings, or
  null bitmaps—only the archive index and table footers.
- **Fast time-window and point lookups.** Compact per-chunk markers stored in
  each sorted table's footer let binary searches jump directly to the relevant
  chunk for a time range or slice lookup without reading intervening data.
- **Works in the browser without a remote server.** Perfetto's WebAssembly
  engine already runs in a background Web Worker, where it can issue HTTP
  `Range` requests and sliced reads of local files directly.
- **Bounded memory.** Because tables are read in small row groups through a
  bounded in-memory cache, memory usage stays low even when exploring
  multi-gigabyte traces.

## Typical data transfer

Because only touched chunks are fetched, the amount of data read depends on what
you inspect rather than the total size of the trace. On a ~1 GB exported trace
(25 million slices across 500 tracks and 25 million `args` rows):

| Action | Data read | Share of trace |
|---|---:|---:|
| Open trace (metadata only) | ~1.5 MB | < 0.2% |
| Initial UI view (open + 5 visible tracks) | ~4.5 MB | < 0.5% |
| Expand a collapsed track | ~740 KB | < 0.1% |
| Click a slice (`name` + `args`) | ~390 KB | < 0.05% |

## Next steps

- [Perfetto export format](/docs/reference/parquet-format.md): archive layout,
  Parquet subset, and metadata reference.
- [Deep linking to the Perfetto UI](/docs/visualization/deep-linking-to-perfetto-ui.md):
  opening hosted traces by URL or `postMessage`.
- [Visualising large traces](/docs/visualization/large-traces.md): native
  accelerator (`trace_processor server http`) and parallel instances.
- [trace_processor CLI reference](/docs/reference/trace-processor-cli.md#subcommand-export):
  all `export` formats (`perfetto`, `arrow_tar`, `arrow_zstd_tar`, `sqlite`).
