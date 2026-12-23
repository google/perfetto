# TrackEvent config and SQL schema reference

## {#matching-rules} Category and tag matching rules

When a tracing session starts with `track_event`, C, Java, and Rust
(`src/shared_lib/track_event/category_utils.cc`) check categories against
`TrackEventConfig` in this order (first match wins):

1. Exact match in `enabled_categories` -> **enabled**
2. Exact match in `enabled_tags` -> **enabled**
3. Exact match in `disabled_categories` -> **disabled**
4. Exact match in `disabled_tags` (empty lists default to `["slow", "debug"]`)
   -> **disabled**
5. Pattern match in `enabled_categories` -> **enabled**
6. Pattern match in `enabled_tags` -> **enabled**
7. Pattern match in `disabled_categories` -> **disabled**
8. Pattern match in `disabled_tags` (empty lists default to `["slow", "debug"]`)
   -> **disabled**

WARNING: `NameMatchesPattern()` checks only the prefix before the **first `'*'`**
and ignores everything after it. A trailing glob like `"net.*"` works as
expected, while `"*net*"` matches every category (same as `"*"`) and `"a.*.b"`
behaves like `"a.*"`. Avoid leading or mid-string `'*'` patterns in categories
and tags.

If none of the 8 rules match, fallback and pass behavior differs between C/Java/Rust and the C++ SDK:

| Behavior | C / Java / Rust vs C++ SDK |
| --- | --- |
| Unmatched category default | **Disabled** in C, Java, and Rust. **Enabled** in the C++ SDK. |
| Default `disabled_tags` | Empty `disabled_tags` defaults to `["slow", "debug"]` in C, Java, and Rust. In the C++ SDK, empty `disabled_tags` and `enabled_tags` give the same default. |
| Wildcard pattern syntax | Prefix before first `*` only in C, Java, and Rust (trailing chars ignored). C++ SDK debug builds `PERFETTO_DCHECK` that `*` is last, and release builds ignore trailing chars. |
| Pass structure and precedence | C, Java, and Rust run 2 passes (`exact`, then `pattern` including `"*"`) and check `enabled_tags` before `disabled_*`. The C++ SDK runs 3 passes (`exact`, prefix `pattern`, global `"*"`) and checks `disabled_*` before `enabled_tags`. |

TIP: To match behavior across every SDK, set `enabled_categories` and
`disabled_categories: "*"` explicitly. If you want `"slow"` or `"debug"`
categories, also list `enabled_tags`.

## {#config-fields} TrackEventConfig field support

Fields defined in
[`protos/perfetto/config/track_event/track_event_config.proto`](/protos/perfetto/config/track_event/track_event_config.proto):

| Field | Support and notes |
| --- | --- |
| `enabled_categories` (`repeated string`) | Supported in all SDKs (prefix before first `*`). Categories to enable. |
| `disabled_categories` (`repeated string`) | Supported in all SDKs (prefix before first `*`). Categories to disable. |
| `enabled_tags` (`repeated string`) | Supported in all SDKs (prefix before first `*`). Category tags to enable. |
| `disabled_tags` (`repeated string`) | Supported in all SDKs (prefix before first `*`). Empty lists default to `["slow", "debug"]`. |
| `disable_incremental_timestamps` (`bool`) | Supported in all SDKs. Emits full timestamps on every packet instead of deltas. |
| `timestamp_unit_multiplier` (`uint64`) | Supported in all SDKs. Scales packet timestamps (default 1 = nanoseconds). |
| `experimental_raw_proto_events` (`bool`) | Java SDK only (v60+). Selects Java-side pre-encoded proto emission (becoming the default Java wire format). |
| `filter_debug_annotations` (`bool`) | C++ SDK only today (**ignored** in C, Java, and Rust). C SDK parity coming soon. |
| `filter_dynamic_event_names` (`bool`) | C++ SDK only today (**ignored** in C, Java, and Rust). C SDK parity coming soon. |
| `enable_thread_time_sampling` (`bool`) | C++ SDK only (**ignored** in C, Java, and Rust). Per-slice thread CPU time sampling. |
| `thread_time_subsampling_ns` (`uint64`) | C++ SDK only (**ignored** in C, Java, and Rust). Subsampling threshold for thread time. |

WARNING: Do not rely on `filter_debug_annotations` or
`filter_dynamic_event_names` for trace redaction in C, Java, or Rust yet. Those
fields are ignored today, with C SDK support planned over the next few months.

<!-- TODO(sashwinbalaji): add support for filter_debug_annotations, filter_dynamic_event_names, and enable_thread_time_sampling in src/shared_lib/track_event/. -->

## {#ftrace-interop} ATrace interop (FtraceConfig)

When migrating an Android component from ATrace to the Perfetto C or Java SDK,
set `atrace_categories_prefer_sdk` alongside `atrace_categories` in
`FtraceConfig`, and enable the matching categories in `track_event_config`.
`traced_probes` still enables all requested `atrace_categories` so unmigrated
processes keep working. When every active session lists a category in
`atrace_categories_prefer_sdk`, `FtraceConfigMuxer` runs
`atrace --prefer_sdk <categories>`. Dual-instrumented processes then suppress
ATrace writes and emit via `track_event` instead. If any concurrent session
requests the category without opting in, the muxer drops it from `--prefer_sdk`
so dual-instrumented processes fall back to ATrace:

```protobuf
data_sources {
  config {
    name: "linux.ftrace"
    ftrace_config {
      atrace_categories: "gfx"
      atrace_categories_prefer_sdk: "gfx"
    }
  }
}
```

## {#sql-schema} Trace Processor SQL schema mapping

Trace Processor imports `TrackEvent` packets from all SDKs into the same
tables and views:

| SDK primitive | Table / view and key columns |
| --- | --- |
| Slice (`SLICE_BEGIN` / `END`, scoped) | `slice` (`id`, `ts`, `dur`, `track_id`, `category`, `name`, `depth`, `parent_id`, `arg_set_id`). Join `track` (or `thread_track` -> `thread` -> `process`) on `slice.track_id = track.id`. |
| Instant (`INSTANT`) | `slice` with `dur = 0`. |
| Debug annotation (`ARG_*`, `addArg`) | `args` (`arg_set_id`, `key`, `int_value`, `real_value`, `string_value`, `display_value`). Keys carry a `debug.` prefix (for example, `EXTRACT_ARG(s.arg_set_id, 'debug.frame_id')`). |
| Typed proto extension field | `args` with `<message>.<field>` keys once descriptors are loaded. See [TrackEvent extensions](/docs/instrumentation/extensions.md). |
| Source location | `args` keys `source_location.file_name`, `source_location.function_name`, `source_location.line_number`. |
| Counter sample (`COUNTER`) | `counter` (`ts`, `track_id`, `value`, `arg_set_id`) joined with `counter_track` (`id`, `name`, `unit`, `description`). `unit_multiplier` scaling is applied at import time. |
| State track (`STATE`) | `state` (`id`, `ts`, `dur`, `track_id`, `category`, `value`, `arg_set_id`) joined with `track` (or `state_track`). Consecutive identical states merge (along with their args), and `NULL` or `""` ends the active state. |
| Causal flow (`FLOW` / `TERMINATING_FLOW`) | `flow` (`id`, `slice_out`, `slice_in`, `arg_set_id`). Join `slice s_out ON f.slice_out = s_out.id` and `slice s_in ON f.slice_in = s_in.id`. |
| Correlation ID | `args` with key `'correlation_id'`. Integer IDs format as `'tp:#<uint64>'`, and string IDs are stored verbatim. |
| Inline / weighted callstack | `__intrinsic_track_event_callstacks` (`slice_id`, `track_id`, `callsite_id`, `end_callsite_id`, `weight`) joined with `slice`, `stack_profile_callsite`, and `stack_profile_frame`. |

### Common verification queries

```sql
-- 1. Slice summary by category and name
SELECT
  category,
  name,
  COUNT(*) AS calls,
  ROUND(AVG(dur) / 1e6, 2) AS avg_ms,
  ROUND(MAX(dur) / 1e6, 2) AS max_ms
FROM slice
GROUP BY category, name
ORDER BY avg_ms DESC;

-- 2. Counter statistics with unit
SELECT
  t.name,
  t.unit,
  COUNT(*) AS samples,
  MIN(c.value) AS min_val,
  MAX(c.value) AS max_val
FROM counter c
JOIN counter_track t ON c.track_id = t.id
GROUP BY t.id;

-- 3. State track transitions
SELECT
  t.name AS track_name,
  s.value AS state_val,
  ROUND(s.dur / 1e6, 2) AS dur_ms
FROM state s
JOIN track t ON s.track_id = t.id
WHERE s.value != ''
ORDER BY s.ts;

-- 4. Causal flow edges
SELECT
  s_out.name AS from_slice,
  s_in.name AS to_slice
FROM flow f
JOIN slice s_out ON f.slice_out = s_out.id
JOIN slice s_in ON f.slice_in = s_in.id;
```
