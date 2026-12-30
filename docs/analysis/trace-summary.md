# Trace Summarization

Trace summarization computes metrics from a trace and returns them in a fixed
format.

## Why Use Trace Summarization?

If you are looking at a single trace, writing SQL queries is usually enough. If
you are building a dashboard or looking for regressions, this gets awkward
because every query returns different columns.

With trace summarization, you write a spec saying which metrics you want and the
result is always the same protobuf message
([`TraceSummary`](https://source.chromium.org/chromium/chromium/src/+/main:third_party/perfetto/protos/perfetto/trace_summary/file.proto;l=53?q=tracesummaryspec)).
You can run the same spec on many traces and process all of the results in the
same way.

## Using Summaries with the Standard Library

The easiest way to write a spec is to use a table from the
[PerfettoSQL Standard Library](/docs/analysis/stdlib-docs.autogen).

For example, the `linux.memory.process` module has a table called
`memory_rss_and_swap_per_process`. This `TraceSummarySpec` uses it to compute
the average memory usage (RSS + Swap) of each process:

```protobuf
// spec.textproto
metric_spec {
  id: "memory_per_process"
  dimensions: "process_name"
  value: "avg_rss_and_swap"
  query: {
    table: {
      table_name: "memory_rss_and_swap_per_process"
    }
    referenced_modules: "linux.memory.process"
    group_by: {
      column_names: "process_name"
      aggregates: {
        column_name: "rss_and_swap"
        op: DURATION_WEIGHTED_MEAN
        result_column_name: "avg_rss_and_swap"
      }
    }
  }
}
```

Save this as `spec.textproto` and run it:

<?tabs>

TAB: Python API

```python
from perfetto.trace_processor import TraceProcessor

with open('spec.textproto', 'r') as f:
    spec_text = f.read()

with TraceProcessor(trace='my_trace.pftrace') as tp:
    summary = tp.trace_summary(
        specs=[spec_text],
        metric_ids=["memory_per_process"]
    )
    print(summary)
```

TAB: Command-line shell

```bash
trace_processor_shell summarize \
  --metrics-v2 memory_per_process \
  my_trace.pftrace spec.textproto
```

</tabs?>

## Reducing Duplication with Templates

If you want several metrics from the same query, e.g. the minimum, maximum and
average memory usage of a process, use a
[`TraceMetricV2TemplateSpec`](/protos/perfetto/trace_summary/v2_metric.proto).
This saves you from repeating the `query` and `dimensions` for each metric, and
it's also faster because the query only runs once.

This template computes the minimum, maximum and duration-weighted average of
RSS+Swap for each process:

```protobuf
// spec.textproto
metric_template_spec {
  id_prefix: "memory_per_process"
  dimensions: "process_name"
  value_columns: "min_rss_and_swap"
  value_columns: "max_rss_and_swap"
  value_columns: "avg_rss_and_swap"
  query: {
    table: {
      table_name: "memory_rss_and_swap_per_process"
    }
    referenced_modules: "linux.memory.process"
    group_by: {
      column_names: "process_name"
      aggregates: {
        column_name: "rss_and_swap"
        op: MIN
        result_column_name: "min_rss_and_swap"
      }
      aggregates: {
        column_name: "rss_and_swap"
        op: MAX
        result_column_name: "max_rss_and_swap"
      }
      aggregates: {
        column_name: "rss_and_swap"
        op: DURATION_WEIGHTED_MEAN
        result_column_name: "avg_rss_and_swap"
      }
    }
  }
}
```

It creates three metrics:

- `memory_per_process_min_rss_and_swap`
- `memory_per_process_max_rss_and_swap`
- `memory_per_process_avg_rss_and_swap`

You can compute any or all of them:

<?tabs>

TAB: Python API

```python
from perfetto.trace_processor import TraceProcessor

with open('spec.textproto', 'r') as f:
    spec_text = f.read()

with TraceProcessor(trace='my_trace.pftrace') as tp:
    summary = tp.trace_summary(
        specs=[spec_text],
        metric_ids=[
            "memory_per_process_min_rss_and_swap",
            "memory_per_process_max_rss_and_swap",
            "memory_per_process_avg_rss_and_swap",
        ]
    )
    print(summary)
```

TAB: Command-line shell

```bash
trace_processor_shell summarize \
  --metrics-v2 memory_per_process_min_rss_and_swap,memory_per_process_max_rss_and_swap,memory_per_process_avg_rss_and_swap \
  my_trace.pftrace spec.textproto
```

</tabs?>

## Adding Units and Polarity

You can also say what unit a metric is in and whether higher or lower values are
better (its polarity). Tools which read the summary can use this, e.g. to decide
whether a change is a regression.

To do this, use `value_column_specs` instead of `value_columns`. Here is the
same example, with the values in `BYTES` and lower being better:

```protobuf
// spec.textproto
metric_template_spec {
  id_prefix: "memory_per_process"
  dimensions: "process_name"
  value_column_specs: {
    name: "min_rss_and_swap"
    unit: BYTES
    polarity: LOWER_IS_BETTER
  }
  value_column_specs: {
    name: "max_rss_and_swap"
    unit: BYTES
    polarity: LOWER_IS_BETTER
  }
  value_column_specs: {
    name: "avg_rss_and_swap"
    unit: BYTES
    polarity: LOWER_IS_BETTER
  }
  query: {
    table: {
      table_name: "memory_rss_and_swap_per_process"
    }
    referenced_modules: "linux.memory.process"
    group_by: {
      column_names: "process_name"
      aggregates: {
        column_name: "rss_and_swap"
        op: MIN
        result_column_name: "min_rss_and_swap"
      }
      aggregates: {
        column_name: "rss_and_swap"
        op: MAX
        result_column_name: "max_rss_and_swap"
      }
      aggregates: {
        column_name: "rss_and_swap"
        op: DURATION_WEIGHTED_MEAN
        result_column_name: "avg_rss_and_swap"
      }
    }
  }
}
```

The `unit` and `polarity` are included in the `TraceMetricV2Spec` of each metric
in the output.

## Using Summaries with Custom SQL Modules

To compute metrics from your own events, you can write your own SQL modules and
load them into Trace Processor. A SQL package is a directory containing `.sql`
files, each of which becomes a module.

For example, say your app has slices named `game_frame` and you want the
average, minimum and maximum duration of a frame.

First, create this directory structure:

```
my_sql_modules/
└── my_game/
    └── metrics.sql
```

In `metrics.sql`, create a view which computes the durations:

```sql
-- my_sql_modules/my_game/metrics.sql
CREATE PERFETTO VIEW game_frame_stats AS
SELECT
  'game_frame' AS frame_type,
  MIN(dur) AS min_duration_ns,
  MAX(dur) AS max_duration_ns,
  AVG(dur) AS avg_duration_ns
FROM slice
WHERE name = 'game_frame'
GROUP BY 1;
```

Then create a `spec.textproto` with a template which uses the view:

```protobuf
// spec.textproto
metric_template_spec {
  id_prefix: "game_frame"
  dimensions: "frame_type"
  value_columns: "min_duration_ns"
  value_columns: "max_duration_ns"
  value_columns: "avg_duration_ns"
  query: {
    table: {
      // The module name is the package name (the package directory's name)
      // followed by the path relative to the package root, with the .sql
      // extension removed.
      table_name: "game_frame_stats"
    }
    referenced_modules: "my_sql_modules.my_game.metrics"
  }
}
```

Finally, compute the summary, passing the path to your package:

<?tabs>

TAB: Python API

Use the `add_sql_packages` argument of `TraceProcessorConfig`:

```python
from perfetto.trace_processor import TraceProcessor, TraceProcessorConfig

# Path to your custom SQL modules directory
sql_package_path = './my_sql_modules'

config = TraceProcessorConfig(
    add_sql_packages=[sql_package_path]
)

with open('spec.textproto', 'r') as f:
    spec_text = f.read()

with TraceProcessor(trace='my_trace.pftrace', config=config) as tp:
    # Requesting one, some, or all of the generated metrics.
    summary = tp.trace_summary(
        specs=[spec_text],
        metric_ids=[
            "game_frame_min_duration_ns",
            "game_frame_max_duration_ns",
            "game_frame_avg_duration_ns"
        ]
    )
    print(summary)
```

TAB: Command-line shell

Use the `--add-sql-package` flag. You can list the metrics or use `all` to
compute all of them.

```bash
trace_processor_shell summarize \
  --add-sql-package ./my_sql_modules \
  --metrics-v2 game_frame_min_duration_ns,game_frame_max_duration_ns,game_frame_avg_duration_ns \
  my_trace.pftrace spec.textproto
```

</tabs?>

## Common Patterns and Techniques

### Column Transformations

Use `select_columns` to rename columns or transform them with SQL expressions.
Each `SelectColumn` has two fields:

- `column_name_or_expression`: the name of a column or a SQL expression.
- `alias`: the new name for the column.

#### Example: Renaming and Transforming Columns

This renames `ts` to `timestamp` and adds a `dur_ms` column by converting `dur`
from nanoseconds to milliseconds:

```protobuf
query: {
  table: {
    table_name: "slice"
  }
  select_columns: {
    column_name_or_expression: "ts"
    alias: "timestamp"
  }
  select_columns: {
    column_name_or_expression: "dur / 1000000"
    alias: "dur_ms"
  }
}
```

### Analyzing Time Intervals with `interval_intersect`

Use `interval_intersect` to only look at data from certain periods of time, e.g.
the CPU usage of a thread during a "Critical User Journey" (CUJ) or the memory
usage of a process while the user is scrolling.

It takes a `base` query and one or more `interval` queries. The result contains
the rows from `base` which overlap with at least one row from _each_ of the
`interval` queries.

#### Example: CPU Time during a Specific CUJ Slice

This computes the total CPU time of the thread `bar` during any "baz\_\*" slice
from the "system_server" process:

```protobuf
// In a metric_spec with id: "bar_cpu_time_during_baz_cujs"
query: {
  interval_intersect: {
     base: {
       // The base data is the CPU scheduling slices of each thread.
       table: {
         table_name: "sched_with_thread_process"
       }
       referenced_modules: "sched.with_context"
       filters: {
         column_name: "thread_name"
         op: EQUAL
         string_rhs: "bar"
       }
     }
     interval_intersect: {
       // The intervals are the "baz_*" slices.
       simple_slices: {
         slice_name_glob: "baz_*"
         process_name_glob: "system_server"
       }
     }
  }
  group_by: {
    // We sum the CPU time from the intersected intervals.
    aggregates: {
      column_name: "dur"
      op: SUM
      result_column_name: "total_cpu_time"
    }
  }
}
```

### Composing Queries with `dependencies`

If your query is written in SQL, you can use the results of other structured
queries in it with the `dependencies` field. Give each dependency an `alias` and
use this in the SQL as if it were a table.

#### Example: Joining slices with tracks

This joins the `slice` and `track` tables, with each one defined as a
dependency:

```protobuf
query: {
  sql: {
    sql: "SELECT s.id, s.ts, s.dur, t.track_name FROM $slice_table s JOIN $track_table t ON s.track_id = t.id"
    column_names: "id"
    column_names: "ts"
    column_names: "dur"
    column_names: "track_name"
    dependencies: {
      alias: "slice_table"
      query: {
        table: {
          table_name: "slice"
        }
      }
    }
    dependencies: {
      alias: "track_table"
      query: {
        table: {
          table_name: "track"
        }
      }
    }
  }
}
```

### Adding Trace-Wide Metadata

You can add key-value metadata to a summary, such as the device model or OS
version. This is useful for grouping or filtering the results when you have many
traces.

First, add a query to your spec which returns "key" and "value" columns:

```protobuf
// In spec.textproto, alongside your metric_spec definitions
query {
  id: "device_info_query"
  sql {
    sql: "SELECT 'device_name' AS key, 'Pixel Test' AS value"
    column_names: "key"
    column_names: "value"
  }
}
```

Then, when you compute the summary, specify this query as well as the metrics:

<?tabs>

TAB: Python API

Pass both `metric_ids` and `metadata_query_id`:

```python
summary = tp.trace_summary(
    specs=[spec_text],
    metric_ids=["game_frame_avg_duration_ns"],
    metadata_query_id="device_info_query"
)
```

TAB: Command-line shell

Use both `--metrics-v2` and `--metadata-query`:

```bash
trace_processor_shell summarize \
  --metrics-v2 game_frame_avg_duration_ns \
  --metadata-query device_info_query \
  my_trace.pftrace spec.textproto
```

</tabs?>

### Output Format

The output is a `TraceSummary` protobuf message. Its `metric_bundles` field is a
list of `TraceMetricV2Bundle` messages, each containing the results for one or
more metrics.

All the metrics from a template are in the same bundle and share the same rows,
so the dimensions are only written once per row.

#### Example Output

For the `memory_per_process` template above, the output looks like this:

```protobuf
# In TraceSummary's metric_bundles field:
metric_bundles {
  # The specs for all three metrics generated by the template.
  specs {
    id: "memory_per_process_min_rss_and_swap"
    dimensions: "process_name"
    value: "min_rss_and_swap"
    # ... query details ...
  }
  specs {
    id: "memory_per_process_max_rss_and_swap"
    dimensions: "process_name"
    value: "max_rss_and_swap"
    # ... query details ...
  }
  specs {
    id: "memory_per_process_avg_rss_and_swap"
    dimensions: "process_name"
    value: "avg_rss_and_swap"
    # ... query details ...
  }
  # Each row contains one set of dimensions and three values, corresponding
  # to the three metrics in `specs`.
  row {
    values { double_value: 100000 } # min
    values { double_value: 200000 } # max
    values { double_value: 123456.789 } # avg
    dimension { string_value: "com.example.app" }
  }
  row {
    values { double_value: 80000 } # min
    values { double_value: 150000 } # max
    values { double_value: 98765.432 } # avg
    dimension { string_value: "system_server" }
  }
  # ...
}
```

## Comparison with the Legacy Metrics System

Trace summarization replaces Perfetto's previous metrics system, often called
"v1 metrics".

With v1 metrics, you had to write your own protobuf schema for the output of
each metric. This was flexible, but it was hard to learn and meant that tools
couldn't handle metrics in a generic way. With trace summarization, the output
is always a `TraceSummary` and you only need to write the query and say which
columns are the dimensions and values.

## Extending

You can add vendor extensions to the `ValueColumnSpec` message, e.g. to
configure how a dashboard should aggregate a metric across traces.

We recommend only using these for tools built on top of Perfetto, not for
changing how a metric is computed from a single trace.

## Reference

### Running Summaries

<?tabs>

TAB: Python API

Use the `trace_summary` method of the `TraceProcessor` class:

```python
from perfetto.trace_processor import TraceProcessor

# Assume 'tp' is an initialized TraceProcessor instance
# and 'spec_text' contains your TraceSummarySpec.

summary_proto = tp.trace_summary(
    specs=[spec_text],
    metric_ids=["example_metric"],
    metadata_query_id="device_info_query"
)

print(summary_proto)
```

It takes the following arguments:

- **`specs`**: A list of `TraceSummarySpec` definitions (as text or bytes).
- **`metric_ids`**: An optional list of metric IDs to compute. If `None`, all
  metrics in the specs are computed.
- **`metadata_query_id`**: An optional ID of a query to run for trace-wide
  metadata.

TAB: Command-line shell

Use the `summarize` subcommand. The first positional argument is the trace and
the rest are spec files.

- **Run specific metrics by ID:** Provide a comma-separated list of metric IDs
  using the `--metrics-v2` flag.
  ```bash
  trace_processor_shell summarize \
    --metrics-v2 METRIC_ID_1,METRIC_ID_2 \
    TRACE_FILE YOUR_SPEC_FILE
  ```
- **Run all metrics defined in the spec:** Use the keyword `all`.
  ```bash
  trace_processor_shell summarize \
    --metrics-v2 all \
    TRACE_FILE YOUR_SPEC_FILE
  ```
- **Output Format:** Control the output format with `--format`.
  - `text`: Human-readable text protobuf (default).
  - `binary`: Binary protobuf.

NOTE: The older `--summary --summary-spec FILE --summary-metrics-v2 IDS
--summary-format FORMAT` flags still work and produce the same output. See the
[Trace Processor reference](/docs/reference/trace-processor-cli.md#subcommands)
for more details.

</tabs?>

### [`TraceSummarySpec`](/protos/perfetto/trace_summary/file.proto)

The top-level message for configuring a summary. It contains:

- **`metric_spec` (repeated
  [`TraceMetricV2Spec`](/protos/perfetto/trace_summary/v2_metric.proto))**:
  Defines individual metrics.
- **`query` (repeated
  [`PerfettoSqlStructuredQuery`](/protos/perfetto/perfetto_sql/structured_query.proto))**:
  Defines shared queries that can be referenced by metrics or used for
  trace-wide metadata.

### [`TraceSummary`](/protos/perfetto/trace_summary/file.proto)

The top-level message for the output of a summary. It contains:

- **`metric_bundles` (repeated
  [`TraceMetricV2Bundle`](/protos/perfetto/trace_summary/v2_metric.proto))**:
  The computed results for each metric.
- **`metadata` (repeated `Metadata`)**: Key-value pairs of trace-level metadata.

### [`TraceMetricV2Spec`](/protos/perfetto/trace_summary/v2_metric.proto)

Defines a single metric.

- **`id` (string)**: A unique identifier for the metric.
- **`dimensions` (repeated string)**: Columns that act as dimensions.
- **`value` (string)**: The column containing the metric's numerical value.
- **`unit` (oneof)**: The unit of the metric's value (e.g. `TIME_NANOS`, `BYTES`). Can also be a `custom_unit` string.
- **`polarity` (enum)**: Whether a higher or lower value is better (e.g. `HIGHER_IS_BETTER`, `LOWER_IS_BETTER`).
- **`query`
  ([`PerfettoSqlStructuredQuery`](/protos/perfetto/perfetto_sql/structured_query.proto))**:
  The query to compute the data.

### [`TraceMetricV2TemplateSpec`](/protos/perfetto/trace_summary/v2_metric.proto)

Defines several metrics which share the same query and dimensions. The results
are in a single
[`TraceMetricV2Bundle`](/protos/perfetto/trace_summary/v2_metric.proto).

- **`id_prefix` (string)**: A prefix for the IDs of all generated metrics.
- **`dimensions` (repeated string)**: The shared dimensions for all metrics.
- **`value_columns` (repeated string)**: A list of columns from the query. Each
  column will generate a unique metric with the ID `<id_prefix>_<value_column>`.
- **`value_column_specs` (repeated `ValueColumnSpec`)**: A list of value column
  specifications, allowing each to have a unique `unit` and `polarity`, as well
  as any necessary vendor extensions configuring how to manage aggregation
  across traces.
- **`query`
  ([`PerfettoSqlStructuredQuery`](/protos/perfetto/perfetto_sql/structured_query.proto))**:
  The shared query that computes the data for all metrics.

### [`TraceMetricV2Bundle`](/protos/perfetto/trace_summary/v2_metric.proto)

Contains the results for one or more metrics which are bundled together.

- **`specs` (repeated `TraceMetricV2Spec`)**: The specs for all the metrics in
  the bundle.
- **`row` (repeated `Row`)**: Each row contains the dimension values and all the
  metric values for that set of dimensions.

### [`PerfettoSqlStructuredQuery`](/protos/perfetto/perfetto_sql/structured_query.proto)

A structured way to define a PerfettoSQL query. It has a source and, optionally,
`filters`, `group_by` and `select_columns`.

#### Query Sources

The source can be one of the following:

- **`table`**: A PerfettoSQL table or view.
- **`sql`**: An arbitrary SQL `SELECT` statement.
- **`simple_slices`**: A convenience for querying the `slice` table.
- **`inner_query`**: A nested structured query.
- **`inner_query_id`**: A reference to a shared structured query.
- **`interval_intersect`**: A time-based intersection of a `base` data source
  with one or more `interval` data sources.

#### Query Operations

These are applied to the source in order:

- **`filters`**: A list of conditions to filter rows.
- **`group_by`**: Groups rows and applies aggregate functions.
- **`select_columns`**: Selects and optionally renames columns.

#### Aggregation Operators

You can use these aggregate functions in `group_by`:

| Operator                 | Description                                                                                                                                            |
| ------------------------ | ------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `COUNT`                  | Counts the number of rows in each group. If no `column_name` is specified, this becomes `COUNT(*)` (count all rows). |
| `SUM`                    | Calculates the sum of a numerical column.                                                                                                              |
| `MIN`                    | Finds the minimum value of a numerical column.                                                                                                         |
| `MAX`                    | Finds the maximum value of a numerical column.                                                                                                         |
| `MEAN`                   | Calculates the average value of a numerical column.                                                                                                    |
| `MEDIAN`                 | Calculates the 50th percentile of a numerical column.                                                                                                  |
| `DURATION_WEIGHTED_MEAN` | Calculates the duration-weighted average of a numerical column. This is useful for time-series data where values should be weighted by their duration. |
| `PERCENTILE`             | Calculates a given percentile of a numerical column. The percentile is specified in the `percentile` field of the `Aggregate` message.                   |

##### Aggregation Field Requirements

- **`COUNT`**: `column_name` is optional. If omitted, it defaults to `COUNT(*)`.
- **`SUM`, `MIN`, `MAX`, `MEAN`, `MEDIAN`, `DURATION_WEIGHTED_MEAN`**: `column_name` is required.
- **`PERCENTILE`**: Both `column_name` and `percentile` are required.

##### Example: Calculating the 99th Percentile

This computes the 99th percentile of the `dur` column in the `slice` table:

```protobuf
query: {
  table: {
    table_name: "slice"
  }
  group_by: {
    aggregates: {
      column_name: "dur"
      op: PERCENTILE
      result_column_name: "p99_dur"
      percentile: 99
    }
  }
}
```
