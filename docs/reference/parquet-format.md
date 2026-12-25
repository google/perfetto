# Perfetto export format

This page documents the archive and Parquet subset written and loaded by
`trace_processor export perfetto`.

For a usage guide and overview, see
[Lazy loading with Perfetto exports](/docs/visualization/remote-parquet-traces.md).

NOTE: The `perfetto` export format is **internal and version-coupled**, not a
public Parquet import API. Trace Processor only loads `.parquet` files declared
by a `perfetto_manifest.json` written by `trace_processor export perfetto`
(format version `5`); standalone or externally produced `.parquet` files are
rejected. For cross-version external interchange, use `arrow_tar` or
`arrow_zstd_tar`.

## {#archive} Archive structure

`trace_processor export perfetto` writes an uncompressed `ustar` tar archive:

```text
perfetto_manifest.json          # first: schemas and row counts
__intrinsic_slice.parquet       # one member per non-empty static table
__intrinsic_args.parquet
...
.perfetto_index.json            # byte offsets and sizes of all members
.perfetto_footer.json           # always 1 block at file_size - 2048
```

- **`perfetto_manifest.json`** is always the first member (offset `0`). It lists
  every exported table under `perfetto_manifest.files[]` with its path
  (`<table>.parquet`), format version (`5`), row count, and column schemas
  (name, type, nullability, sort order, and duplicate info). Placing it first
  lets streaming readers validate schemas before reading any table data.
- **`.perfetto_index.json`** records the exact byte `offset` and `size` of
  `perfetto_manifest.json` and every `<table>.parquet` member in the archive.
- **`.perfetto_footer.json`** is always at most 512 bytes, so its tar header
  always sits at `file_size - 2048` (1024-byte tar EOF + 512-byte payload +
  512-byte header). It stores `index_offset` and `index_size`, allowing remote
  readers to locate `.perfetto_index.json` without scanning the archive. Because
  both trailing files start with `.`, sequential tar readers ignore them.
- **Omitted tables:** empty tables and session-local tables
  (`__intrinsic_trace_file`, `__intrinsic_trace_import_logs`,
  `__intrinsic_build_flags`, `__intrinsic_modules`, `__intrinsic_metadata`,
  `__intrinsic_stats`, `__intrinsic_histogram_bucket`) are not exported.
- **Validation on load:** Trace Processor validates every declared table against
  the current build's schemas, rejects any undeclared or standalone Parquet
  file, and attaches each table lazily.

## {#layout} Parquet file layout

Each `<table>.parquet` member uses a minimal subset of Apache Parquet 1.0 in
**row-group-major** order:

```text
+-------------------------------------------------------+
| "PAR1" (4 bytes)                                      |
+-------------------------------------------------------+
| RowGroup 0 (32,768 rows)                              |
|   ColumnChunk 0: [DictionaryPage?] DataPage (ZSTD)    |
|   ColumnChunk 1: [DictionaryPage?] DataPage (ZSTD)    |
|   ...                                                 |
+-------------------------------------------------------+
| RowGroup 1 ...                                        |
+-------------------------------------------------------+
| FileMetaData (Thrift Compact Protocol, uncompressed)  |
+-------------------------------------------------------+
| footer_length (uint32 little-endian)                  |
+-------------------------------------------------------+
| "PAR1" (4 bytes)                                      |
+-------------------------------------------------------+
```

- **Row group size:** `32,768` rows (the final row group holds the remainder).
- **Footer reading:** opening a table reads only the trailing `FileMetaData`
  footer; no column pages, string dictionaries, or nullability bitmaps are read
  upfront.

## {#subset} Parquet subset

### {#types} Column types

| Perfetto type | Parquet physical type | Converted type | Notes |
|---|---|---|---|
| `Id` | *(omitted)* | — | Implicit `0..num_rows-1`; reconstructed from `FileMetaData.num_rows`. |
| `Uint32` | `INT32` | `UINT_32` | 4-byte little-endian `PLAIN`. |
| `Int32` | `INT32` | *(none)* | 4-byte little-endian `PLAIN`. |
| `Int64` | `INT64` | *(none)* | 8-byte little-endian `PLAIN`. |
| `Double` | `DOUBLE` | *(none)* | 8-byte IEEE-754 `PLAIN`. |
| `String` | `BYTE_ARRAY` | `UTF8` | Per-row-group `DICTIONARY_PAGE` (`PLAIN`) + `DATA_PAGE` (`RLE_DICTIONARY`). |

### {#pages} Compression and encoding

- **Compression:** `ZSTD` on all page payloads (Parquet V1 page headers are
  uncompressed Thrift Compact Protocol).
- **Numeric columns:** one `PLAIN`-encoded `DATA_PAGE` per row group containing
  non-null values.
- **String columns:** one `PLAIN` `DICTIONARY_PAGE` and one `RLE_DICTIONARY`
  `DATA_PAGE` per row group, so strings are only decoded for row groups a query
  actually reads.
- **Nullability:** nullable columns (`OPTIONAL` repetition type) store standard
  Parquet V1 definition levels inside each row group's `DATA_PAGE` rather than
  in the file footer, so nullability bitmaps are decoded lazily per row group.

## {#metadata} Acceleration metadata

Perfetto stores optional lookup metadata in `FileMetaData.key_value_metadata`.
Each value is encoded as a 4-byte little-endian uncompressed length followed by
a Zstd-compressed payload:

| Key | Written when | Payload | Purpose |
|---|---|---|---|
| `perfetto.chunk_firsts.<col>` | Non-null, non-string column is `Sorted` or `SetIdSorted` | First value of each 2,048-row chunk (`uint64` LE) | Binary-search directly to the target chunk without reading intervening data. |

## {#remote} Remote and browser loading

- **Fetch strategy:** Tables fetch individual `(row_group, column)` chunks on
  demand so point lookups and filtered scans only transfer touched columns,
  keeping a bounded in-memory L1 cache of recently decoded row groups per
  column.
- **Transport:** Native builds read via standard file I/O or HTTP `Range`
  requests. In WebAssembly, the engine runs in a dedicated Web Worker and uses
  HTTP `Range` requests for remote URLs and sliced reads for local files.

## Next steps

- [Lazy loading with Perfetto exports](/docs/visualization/remote-parquet-traces.md):
  tutorial and overview.
- [Visualising large traces](/docs/visualization/large-traces.md): overview of
  large-trace workflows.
- [Trace manifest format](/docs/reference/perfetto-manifest.md): normative
  reference for `perfetto_manifest.json`.
