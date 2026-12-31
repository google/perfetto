# PerfettoSQL Pipe Operator Implementation Notes

This page describes how pipelines are compiled and run, and how each stage is
implemented.

> **Warning:** Pipe syntax and its implementation are **experimental and
> unstable**. Do **not** rely on anything described here. Both the syntax and
> the execution behavior can and will change without notice.

Related pages:

- [PerfettoSQL Pipe Syntax Reference](/docs/analysis/perfetto-sql-pipe-syntax.md)
- [Migrating to PerfettoSQL Pipe Syntax](/docs/analysis/perfetto-sql-pipe-migration.md)
- [Getting Started with PerfettoSQL Pipe Syntax](/docs/analysis/perfetto-sql-pipe-getting-started.md)

---

## From Query to Rows

Code: `/src/trace_processor/perfetto_sql/pipeline/`

1. **Compile.** `Compiler` turns the parsed pipeline into a `LogicalPlan`: a
   tree of `PlanNode`s, one per source or stage, each holding a
   `PlanOperation`. Names are resolved and types checked here, so errors point
   at the token at fault.
2. **Place filters.** `SimplifyOuterJoins` makes inner each `LEFT JOIN` whose
   unmatched rows a condition above drops, then `PlaceFilters` moves each
   `WHERE` condition down past the stages it commutes with (see
   [Filter placement](#filter-placement)).
3. **Prune.** `PruneColumns` drops what nothing reads (see
   [Column pruning](#column-pruning)).
4. **Expand.** A pipeline which is a whole statement, or the body of a
   `PERFETTO TABLE`, is run as it is: its rows are read, or built into the
   table, with no SQLite statement between. Any other pipeline becomes SQL
   reading it (see [Pipelines in SQL](#pipelines-in-sql)): a call of the
   `__intrinsic_pipeline` table function with the pipeline's text, which is
   compiled again when SQLite reads it, or taken from a cache of compiled
   plans.
5. **Lower.** The views read are built into dataframes, as are the relations
   passed in (`BindDataframeArgs`), the bound passes rewrite the plan (see
   [Bound passes](#bound-passes)), and `Lower` turns it into a `PhysicalPlan`
   of executor operators. A table read directly must still have each column
   the plan reads, with the same type; if not, a cached plan is compiled
   again.
6. **Run.** A `RowCursor` pulls batches through the operators, which the
   query's iterator, the table being built or SQLite reads row by row.

Each `PlanOperation` says three things. `Needs` is what it needs of the rows of
each input, such as a column of a given type, rows grouped by some keys and
sorted by `ts`, or a tree order. `Derive` is what it then outputs: its columns,
their types and how the rows are arranged (`OutputProperties`). `Lower` adds its
own operator.

Everything which decides is in one sweep over the plan (`RunBoundPasses`), from
the inputs up. At each node it first lets the operation rewrite the plan
(`Rewrite`). It then compares what each input offers with what the node needs,
and works out the steps it takes: a conversion, sort, grouping or tree order,
each only when the rows are not already that way. It derives the node's output
last, which also types its expressions. Anything wrong with the plan is found
here. Lowering an input runs its steps, so lowering makes no decisions and
cannot fail. A sort nothing read is removed from the plan when a later one
replaces it.

### Pipelines in SQL

SQLite runs SQL, so a pipeline reaches it as SQL. The grammar marks each
pipeline used as SQL, and each source which may be read from SQL, for
syntaqlite's node expander, which replaces them with text once the statement
is parsed, innermost first:

```sql
WITH q AS (SELECT * FROM slice)
SELECT * FROM (FROM q |> SELECT id);

-- becomes
WITH q AS (SELECT * FROM slice)
SELECT * FROM (
  SELECT c0 AS "id"
  FROM __intrinsic_pipeline(
    'FROM &12("id", "ts", "dur", ...) AS "q" |> SELECT id', 'id',
    (SELECT __intrinsic_dataframes(
      12, (SELECT __intrinsic_dataframe_agg('id', "id") FROM "q")))));
```

- The text is all that is kept, in a view say. It is compiled when it is read,
  so it reads the tables as they are then, and checked to output what it did.
- A source which reads a CTE defined around the pipeline can only be read by
  the statement it is in. It becomes `&N(<columns>)` in the text, N being its
  node, and the SQL around the pipeline builds it as a dataframe with only the
  columns the pipeline reads and passes it in. `&N` cannot be written by hand:
  it is only read when a relation tagged N is passed.
- Any other source keeps its text: a table is read directly, and a view or
  subquery is read through SQLite when the pipeline runs.
- A parameter it reads, like `$x`, stays in the text. The statement is
  expanded once it has parsed, so the arguments of the function the pipeline
  is in are known: each parameter is bound to one of them, typed as it is
  declared, and a parameter which is not an argument is refused. The SQL
  around the pipeline passes the values, `__intrinsic_values($x, ...)`, and
  their types. The plan is compiled once for those types, and each run binds
  the values as the executor's bound params: a value compared with a column
  takes that column's type, and one an expression reads is cast to its
  declared type.
- A pipeline which is another's source is compiled with it, so is not
  expanded.
- A query reading a pipeline hands `__intrinsic_pipeline` its equalities,
  ranges and IN lists on the outputs, and the pipeline is compiled with them
  as a `WHERE` on top, comparing with values bound each run, so one plan
  serves every value a join gives it. Filter placement moves the `WHERE`
  down to the scans, where it can search the table. SQLite tests a condition
  again unless its value was known when the query was planned. A `LIMIT` and
  `OFFSET` run in the pipeline only when SQLite tests no condition and sorts
  nothing.

### Pipelines and sinks

A `PhysicalPlan` is its main pipeline plus its other `Pipelines`, which its
steps read only through the run's `Context`. There are two kinds:

- A breaker, such as a sort or an aggregation, holds every row of its input
  before it outputs any. It is the sink of the pipeline before it: `Context`
  builds it the first time the source of the pipeline after it, `Served`, asks
  for it in a run. Lowering keeps breakers among a pipeline's steps, so column
  pruning and expansion see the whole chain, and cuts the pipeline at each one
  when it builds it, as DuckDB's sinks do.
- An operator with more than one input, such as `INTERVAL INTERSECTION OF`,
  reads each extra input through a side pipeline (`AddSidePipeline`) lowered
  the same way. It streams the side pipeline's batches in through `Context`,
  which starts and ends its run with the operator's.

A step reads either kind through a `PipelineUse`, so what runs and when is
decided by `Context` alone.

### Batches

Operators pass columnar batches (`RowBatch`) of up to 2048 rows. Each column is
a view over a flat array, with an optional bitvector for `NULL`s. A batch has
one `Selection`: increasing row indices saying which rows are live. It can only
drop rows, so filtering copies nothing. Reordering rows, as sorting does,
copies them into new buffers (`RowStore::Gather`).

### Filter placement

`PlaceFilters` moves each condition of a `WHERE` down the plan, so rows are
dropped before any work is done on them, and a condition which reaches a scan
can be answered by searching it (see [`WHERE`](#where)). Each operation says,
through `MovesCondition`, which of its inputs a condition on a column can be
tested on instead, with the same rows coming out:

- `ORDER BY`: always.
- `EXTEND` and `SELECT`: a column they don't compute.
- `AGGREGATE` and `DISTINCT`: a group key, as the condition keeps or drops
  whole groups.
- `JOIN`: the side the column comes from. A `LEFT JOIN` outputs every input
  row whatever its right side holds, so a condition on a right side column
  stays above it.

Everything else, such as `LIMIT` and the interval and tree stages, keeps its
conditions above it. Each conjunct of a `WHERE` moves on its own, whatever its
shape, when every column it reads moves to the same input. So an `OR` of one
side's columns moves to that side, and a comparison of columns from both sides
stays above the join. `WHERE`s which meet are merged. A condition moved to one
input of a join adds a node below a node added before it. `PruneColumns`, which
runs next, renumbers the nodes inputs first (`LogicalPlan::SortInputsFirst`).

Before that, `SimplifyOuterJoins` walks down the plan collecting the columns
whose nulls a condition drops (`RejectedNulls`): the column of every `WHERE`
predicate but `IS NULL`, the columns compared directly by any other conjunct
which is a comparison, and the keys of an inner join. Other conjuncts, such
as an `OR`, may keep a null, so they reject none. A column is passed to an input
where `MovesCondition` would move a condition on it. A `LEFT JOIN` told one of
its right side columns is dropped when null (`RejectNulls`) becomes an inner
join, as its unmatched rows, with nulls in every right column, would all be
dropped. The `WHERE` stays, so a matched row with a null in the column is
still dropped. Inner joins can then take conditions on either side, be
reordered and build either side.

### Column pruning

Before lowering, `PruneColumns` walks from the pipeline's output back to its
sources and marks the columns that are read:

- Sources only read live columns. A scan always reads at least one column, so
  it still knows how many rows there are.
- `INTERVAL INTERSECTION OF` only keeps the operand columns that are read.
- Aggregates nobody reads are dropped from `TREE ACCUMULATE`, `INTERVAL
  FLATTEN` and `AGGREGATE`. If no `TREE ACCUMULATE` output is read, the whole
  stage goes.
- `INTERVAL FILL GAPS` drops outputs nobody reads.
- `INTERVALS FROM EVENTS` goes if nothing reads its `dur`, since it passes
  every row through unchanged.
- `WHERE`, `ORDER BY` and `DISTINCT` keep the columns they compare, and
  `AGGREGATE` keeps its keys.

### Bound passes

Some choices need what binding finds: how a table is sorted or indexed, or
the order an input's rows will arrive in. Compiling cannot make them, as it
only sees names and shapes, and lowering cannot either, as it adds steps one
operation at a time and never moves operations.

Binding records what it finds in `Bindings`, beside the plan, and leaves the
plan as it was written. `RunBoundPasses` then runs passes which may reorder,
merge or drop nodes, using those facts. Each pass is defined beside the
operation it rewrites. One sweep from the inputs up runs the rewrites and
derives what each node outputs, so a rewrite at a node sees everything below it
as final, and nothing above it has been derived yet.

What a node derives includes how many rows it is expected to output
(`OutputProperties::estimate`) and what is known of its columns' values
(`ColumnStats`), which choices between plans read. A scan knows its rows
exactly, and each column's distinct values and whether it is a sequence, as a
table's ids are. A `WHERE`, or the conditions a scan searches, keeps the rows
the dataframe's planner expects (`core::RowModel`): one row for an equality on
a unique column, the rows of one distinct value for an equality on another
column, and half for anything else. Conditions on one table don't compound.
`LIMIT` caps the rows, `AGGREGATE` and `DISTINCT` keep one row per group as
far as the keys' distinct values allow, `INTERVAL INTERSECTION` keeps its
smallest operand's, `INTERVAL FILL GAPS` adds its background's, and other
stages keep their first input's.

A join estimates its rows from its keys (`join_planner::EstimateJoinRows`):
its inputs' rows multiplied, divided by each key's domain, the most distinct
values either key column has. A foreign key into a unique key thus keeps the
share of rows a filter left of the unique key's table. The columns of a
composite key depend on each other, so divide by at most the smaller table's
rows. A left join keeps at least its input's rows.

---

## `FROM` {#from}

Code: `operations/scan.cc`, `/src/trace_processor/core/exec/dataframe_scan.cc`

Every source is read as a dataframe by `DataframeScan`.

### Tables

When `FROM` names a finalized dataframe, such as `slice`, `sched` or any
`PERFETTO TABLE`, the pipeline reads its storage directly:

- Only live columns are read, and hidden columns are skipped.
- Column buffers are referenced, not copied.
- Sorted columns are declared as such, so an `ORDER BY` on them is free.
- An `id` column stored as `0, 1, 2, ...` lets `TREE ACCUMULATE` skip its hash
  table.

### Views and subqueries

A view whose body is a pipeline is registered twice: with SQLite, as SQL
reading the pipeline, and with the connection, as the pipeline's text. A
pipeline reading such a view compiles that text in as a subpipeline, so the
two run as one plan with no SQLite between them. `DROP VIEW` and
`CREATE OR REPLACE PERFETTO VIEW` update both.

Any other view, virtual table or `SELECT` subquery has its column names and types
worked out by `RelationAnalyzer` when the pipeline compiles. If it only picks
and renames columns of a finalized table, the table is read directly as above.

Otherwise SQLite runs it once, and `__intrinsic_dataframe_agg` collects the
rows into a dataframe which is passed to the pipeline:

```sql
SELECT __intrinsic_dataframe_agg('<col_0>,<col_2>', "<col_0>", "<col_2>")
FROM <source>
```

Only live columns are listed, so SQLite can skip computing the rest.

---

## `INTERVAL INTERSECTION OF`

Code: `/src/trace_processor/core/exec/interval_intersect.cc`

`INTERVAL INTERSECTION OF` reads all its operands before it outputs anything.

### 1. Reading operands

Each operand is a side pipeline:

- `ts` and `dur` are converted to 64-bit integers. `PER` columns are converted
  to one type across operands; strings are allowed.
- Rows are grouped by the `PER` columns and sorted by `ts` within each group,
  if they are not already.
- Rows with a `NULL` `ts` or `dur` are skipped. A negative bound, or a
  `ts + dur` that overflows, is an error.
- Only operand columns read downstream are kept.

All operands number their `PER` keys in one shared `GroupTable`, so a key has
the same number everywhere. A key that no earlier operand has can produce no
region, so its rows are dropped as they are read. While a lane is read, the
operator notes whether any two of its intervals overlap.

### 2. Intersecting each key

Only keys of the operand with the fewest keys can start a region, so the
operator walks those and skips any key another operand lacks. For each key:

- **No overlaps:** If no operand's intervals overlap each other, one sweep
  moves through all operands at once and writes regions straight to the
  output.
- **Overlaps:** Otherwise the operands narrow the regions one at a time,
  smallest first. Each step uses `IntervalIntersector`, which picks a linear
  sweep, binary search or interval tree depending on the operand and how many
  regions are left.

Regions are stored as flat arrays of bounds and operand rows, so no region
needs its own allocation.

### 3. Output

Regions are output in batches of up to 2048. Each batch holds the region's `ts`
and `dur`, then the kept columns of each operand, copied from the rows the
region came from.

### Names

The compiler puts the region's `ts` and `dur` first in the row, then every
operand column. Each operand column is marked `qualified_only` when only its
alias should find it: the operand's own `ts` and `dur`, and the `PER` columns of
operands after the first. Everything else is found by its bare name too.

---

## `INTERVAL FLATTEN`

Code: `/src/trace_processor/core/exec/interval_flatten.cc`

Input is grouped by the `PER` keys and sorted by `ts` within each group, with a
sort added only if needed.
`IntervalFlatten` then streams through the sorted rows.

A min-heap tracks when active intervals end. Each interval keeps its row's
aggregate states in a slot, and a batch of segments is aggregated together from
the slots live in each, so a segment does not rescan every active interval.
While no input has been `NULL`, aggregates that can remove a value, as counts
and sums can, add each slot at its interval's first segment, remove it at its
end and keep running totals. Otherwise, as for `MIN` and `MAX`, each slot is
merged into a tree over the batch's segments. A sum notes whether it added any
value, so a sum of only `NULL`s stays `NULL`.

Points at one instant are collected and output together once every row
starting there has been read. Their totals include intervals active at that
instant but do not carry into the next segment.

Segments are output in bounded batches; only active intervals are held.
Endpoint and sum arithmetic is checked for overflow.

Unused aggregates are pruned, but the stage stays even with none left, since it
still decides the rows.

---

## `INTERVAL FILL GAPS`

Code: `/src/trace_processor/core/exec/interval_fill_gaps.cc`

The background is a side pipeline, read whole before the input. Both are
grouped by the `PER` keys and sorted by `ts`, and columns shared by the two are
converted to one type.

`IntervalFillGaps` streams through the input, outputs every row unchanged, and
adds a filler for each part of the background that no input row in the same
lane covers. It runs in one of two ways:

- **The background has the `PER` columns, or there are none.** Each background
  row belongs to one lane. A lane with no input is filled whole.
- **The background has no `PER` columns but the input does.** Every input lane
  is filled against the whole background.

A filler takes each column from the background column of the same name, else
the lane's `PER` value, else `NULL`. Fillers never have zero duration, and
output rows are in no particular order.

---

## `INTERVALS FROM EVENTS`

Code: `/src/trace_processor/core/exec/intervals_from_events.cc`

Input is grouped by the `PER` keys and sorted by `ts` within each group, with a
sort added only if needed. `CLOSING LAST AT` takes a constant expression, and
one which reads a column is refused. Its value is held in a hidden column.

`IntervalsFromEvents` passes every row through in order, and adds a `dur`
column laid out like the batch's other columns. Each event's `dur` is written
when the row after it is read: the next event's `ts` if it is in the same lane,
else the close read from the event's own row. Rows without a `ts` sort before
or after a lane's events, so they also end a lane.

The batch's last event only gets its `dur` once the next batch arrives, so
each batch is held until then and output one call late. Holding a batch shares
its buffers and copies nothing. Output batches are the input's, so they stay
full, and the output keeps the input's grouping and group numbers: a later
interval stage with the same `PER` sorts nothing again.

---

## `INTERVAL KEY OVERLAPPING`

Code: `/src/trace_processor/core/exec/interval_key_overlapping.cc`

Input is grouped by the `PER` keys and sorted by `ts` within each group.
`IntervalKeyOverlapping` streams through it, holding only the current lane and
where its span ends so far. A row starts a new span when the lane changes or it
starts after that end.

An `INTERVAL MERGE OVERLAPPING` stage is an `INTERVAL KEY OVERLAPPING` stage
followed by an `AGGREGATE` grouped by the key and the `PER` columns, which also
takes the span's first `ts` and last end. It has no operator of its own.

---

## `TREE ACCUMULATE`

Code:
- `/src/trace_processor/core/exec/tree_number_nodes.cc`
- `/src/trace_processor/core/exec/tree_order.cc`
- `/src/trace_processor/core/exec/tree_accumulate.cc`

A `TREE ACCUMULATE` stage lowers to three steps: numbering nodes, ordering
rows, and accumulating.

### 1. Numbering nodes: `TreeNumberNodes`

The tree operators keep state per node. An `id` can be any 64-bit integer or a
string, so arrays indexed by it could be huge or impossible.

`TreeNumberNodes` adds two dense `Uint32` columns to each batch: the row's node
number, given out `0, 1, 2, ...` in order of first sighting, and its parent's,
or `kNoNode` for a root. Later operators only read these, so per-node arrays
are as long as the input.

It has three paths:

1. **`Id` columns:** When reading an unfiltered dataframe whose `id` is stored
   as `Id`, whose `parent_id` is `Uint32`, and where every parent comes before
   its children, the numbers are copied straight from the columns.
2. **Dense integers:** While the `id`s seen are `0, 1, 2, ...` and every parent
   has been seen, each `id` is its own number and nothing is hashed.
3. **Hash map:** From the first `id` that breaks this, or any string `id`, a
   `FlatHashMap` maps ids to numbers. Ids seen before are added to it first.

### 2. Ordering rows: `TreeChildFirst` and `TreeParentFirst`

Rows must arrive so that what a node depends on is done before it. This needs
no strict depth-first order: subtrees can interleave, since the accumulator
keeps a total per node.

#### `UP`: `TreeChildFirst`

`UP` needs every child before its parent. A row's children may come at the very
end, so `TreeChildFirst` reads all rows before it outputs any:

- It notes whether the input is already child first, or already parent first.
- **Child first:** outputs the rows as they came.
- **Parent first:** outputs them in reverse.
- **Neither:** builds a child list over the node numbers, walks it from the
  roots to get a parent-first order, checks that every row was reached, which
  catches cycles, and reverses it.

#### `DOWN`: `TreeParentFirst`

`DOWN` needs every parent before its children. A row can go as soon as its
parent has, so `TreeParentFirst` streams:

- A bitvector marks the nodes already output.
- A root, or a row whose parent is out, passes straight through. A batch where
  every row passes is forwarded without copying.
- A row that arrives before its parent is copied aside onto its parent's
  waiting list. When the parent is output, its waiting children and their
  waiting descendants follow.
- Only rows that arrive before their parents cost memory or copies.

### 3. Accumulating: `TreeAccumulateUp` and `TreeAccumulateDown`

One streaming operator computes every aggregate of the stage, using the
executor's shared aggregate functions
(`/src/trace_processor/core/exec/aggregate_function.h`), as `INTERVAL FLATTEN`
and `AGGREGATE` do:

- Aggregated integer columns are converted to flat `Int64`; double and string
  columns are read as they are. A sum skips `NULL`s and notes whether it added
  anything, so a sum of nothing is `NULL`. Integer overflow is an error.
- Every node's aggregate states sit in one vector indexed by node number. For
  each batch, every row is added into its node's state, then states are merged
  along the batch's edges in row order:
  - **Up:** Children come first, so when a node arrives its descendants are
    already merged into it. It is then merged into its parent.
  - **Down:** Parents come first, so when a node arrives its parent already
    covers every ancestor. The parent is merged into it.

### 4. Several `TREE ACCUMULATE` stages

- Later stages reuse the first stage's node numbers while `id` and `parent_id`
  are the same columns.
- Two `UP` stages in a row, or two `DOWN` stages, reuse the first stage's row
  order.
- Switching between `UP` and `DOWN` keeps the numbers and reorders the rows.
- Two stages in opposite directions, where the later reads nothing the earlier
  computes, run in whichever order the rows already walk the tree, so only one
  of them reorders the rows (`ReorderTreeFold`). A `GRAPH ... TREE` outputs
  its rows parent-first, so on it a `DOWN` written after an `UP` runs first.

---

## `TREE KEY PATHS`

Code: `/src/trace_processor/core/exec/tree_key_paths.cc`

A `TREE KEY PATHS` stage lowers to `TreeNumberNodes`, `TreeParentFirst` unless
the rows already walk the tree that way, and `TreeKeyPaths`, which streams:

- A batched `GroupTable` numbers the distinct values of the key columns. This
  needs nothing from the tree, so it handles several columns, `NULL`s and
  strings at once.
- Rows then go one at a time, since a child's key needs its parent's and the
  parent can be earlier in the same batch. A row's key is looked up in a
  `FlatHashMap` by its parent's key and its value number, packed in 64 bits.
  Rows being parent first means the parent's key is known.

Memory grows with the number of nodes and paths. No rows are held.

A `TREE MERGE PATHS` stage is a `TREE KEY PATHS` stage followed by an
`AGGREGATE` grouped by the two keys and the columns. It has no operator of its
own.

---

## `GRAPH ... TREE`

Code:
- `/src/trace_processor/core/exec/graph_tree.cc`
- `/src/trace_processor/util/graph.cc`

`NODES`, `EDGES` and `FROM` are each a side pipeline, with their ids converted
to `Int64`. `GraphTree` reads all three before it outputs anything:

- Node rows are kept in a `RowStore`, and each node is numbered by its row.
  Ids close to dense are found through an array, and any others through a
  `FlatHashMap`.
- Edges are grouped by source, keeping the order they arrived in.
- The search or dominator tree runs over these numbers, from the seeds in the
  order they arrived. A dominator tree grows from one extra node with an edge
  to every seed, which is dropped from the output.

The order of the seeds and edges picks between equally good parents, so the
lowering adds nothing which reorders those inputs.

Rows go out parents first, gathering each node's row, with its parent's `id`
and the two `Uint32` columns `TreeNumberNodes` would add. The lowering records
these as a `DOWN` walk of `id` and `parent_id`, so a `TREE ACCUMULATE DOWN`
after it needs no other operator, and an `UP` one only reverses the rows.

---

## `AGGREGATE`

Code: `/src/trace_processor/core/exec/hash_aggregate.cc`

`AGGREGATE` lowers to one `HashAggregate`, which reads all input before
outputting. `GroupTable` hashes each row's keys to find its group, numbering
groups in the order they are first seen. Integer keys of any width compare
equal by value, strings by their interned id, and `NULL`s equal each other.
Each group's aggregate states sit beside its keys, and every row is added as it
is read, so memory grows with the number of groups, not rows. At the end,
groups are output in the order they were first seen. If the input was sorted by
the keys, the output is declared sorted too.

Without `GROUP BY` there is one group, which is output even when there were no
rows.

Unused aggregates are pruned. The stage itself always stays, since it decides
the rows.

The compiler replaces the row with the keys and then the aggregates, and clears
all aliases.

---

## `JOIN`

Code: `operations/join.cc`, `join_planner.cc`, `join_regions.cc`,
`/src/trace_processor/core/exec/join.cc`

The build side runs first, in a pipeline of its own ending in a `JoinBuild`
sink, which stores its rows. While its key is one integer column counting up
by one, as a table's ids do, a key's row is found by subtracting the first
key. Otherwise the keys are hashed in a `GroupTable`, and each key's rows are
chained from the last to the first. The other side then streams through
`Join`, which pairs each row with one build row per round, so no batch it
outputs is bigger than its input. A left join outputs a batch's unmatched rows
after its matched ones.

`JOIN`'s rewrite chooses which input to build from the estimates
(`join_planner::ChooseBuildSide`): the one cheaper to build, its rows times
its stored columns plus one, ten times more when its key is not a sequence
and so must be hashed, then one whose key is unique. A left join builds its
right side. The choice is kept in `PlannedNode::build_input`, not in
the plan, so it is made again for each run's inputs. Building the input stores
all its columns, as probing with it passes them all on.

The root `JOIN` of a region of three or more relations joined by joins also
chooses the order they are joined in (`PlanJoinRegion`, `join_regions.cc`).
The region's equalities become a graph between its relations. Columns equal
through several inner joins are one equivalence set, with an edge between
each pair of its relations, when each is compared exactly: integers with
integers, or columns of one type. A join read by more than one node is a
relation of its own. A `LEFT JOIN` is one edge holding all its
equalities, whose right side is frozen as written: it is one relation of the
region, and nothing joins into it. Its left side needs only the relations its
keys read, so inner joins move across it, and two `LEFT JOIN`s off one
relation commute. One that reads the right side of a `LEFT JOIN` below keeps
their written order. These are a conservative form of Moerkotte, Fender and
Eich's conflict rules. An inner join never reads a `LEFT JOIN`'s right side
here, as `SimplifyOuterJoins` has made such a `LEFT JOIN` inner. The rows of a
set of relations are estimated once, joining them in written order
(`join_planner::SetRows`), so every tree of the set agrees on them.
`join_planner::PlanExactly` tries every split of every set of up to 10
relations and keeps the cheapest tree. Larger regions, up to
64 relations, are planned by `join_planner::PlanGreedily`, which repeatedly
joins the two trees whose join makes the fewest rows. A tree costs the rows
each of its joins makes plus what building one side costs
(`join_planner::BuildCost` of the side `ChooseBuildSide` picks), so ordering
and build-side choice price joins with one function. `join_planner::SplitOf`
decides whether two sets may be joined, for every search. A tree no cheaper
than the written one keeps the written order. The region is rebuilt in the
nodes its joins held, keyed on one column pair per equivalence set crossing
each join, keeping the build side the planner chose for each join, and each
new join outputs what is read above it. A region with two columns of one
relation in an equivalence set keeps its written order.

---

## `WHERE`

Code: `operations/where.cc`, `/src/trace_processor/core/exec/filter.cc`

A `WHERE` holds its condition as a list of conjuncts, the operands of its
top-level `AND`s, each an expression. `BETWEEN` is two conjuncts, and `x OR
NULL`, as an `IN` list with a `NULL` is, is `x`, since it keeps the same rows.
A conjunct testing a column against literals, such as `x > 5`, `5 < x`,
`x IN (1, 2)`, `x GLOB 'a*'` or `x IS NULL`, is a predicate (`MatchPredicate`).
Every pass asks the same matcher which conjuncts are predicates, so none keeps
a second form of them.

The `WHERE` lowers to one streaming `Filter`. Each predicate's literal, or `IN`
list, is cast to its column's type once, during lowering, and stored with the
plan (`PhysicalPlan::filter_values()`). A string is cast to its id in the
string pool, so `=` and `!=` compare ids, and a string no row holds matches
nothing. Casting during lowering is safe because a plan is lowered for each
cursor, after its inputs are bound, so every string they hold is in the pool. A
column with no known type is first converted to the literals' type, a string
if any literal is one. `IS [NOT] NULL` reads any column, including one carrying
a type per row. `Filter` compares with the same kernels as the dataframe's own
filters and narrows each batch's selection, so nothing is copied.

A `GLOB` runs its pattern on each row's string, or first on every string in the
pool, after which each row is a bit test. Matching the pool first costs less
when there are more rows than strings, so planning chooses it when at least as
many rows are expected to reach the `GLOB` as the pool has strings
(`OutputProperties::ShouldMatchPool`). A string interned after the pool was
matched is matched when read. A `GLOB` inside an expression chooses the same
way.

A bound pass (`SearchScans`) moves into each scan a `WHERE` reads directly the
conditions the scan can answer by searching, choosing as the dataframe's own
planner does (`SortedFilterStrategy`, `GetBestIndexForFilterSpecs`):

- If a condition can match no row, such as a string the pool does not hold,
  the scan becomes an `EmptySource`.
- Otherwise conditions on sorted columns without nulls become a `SortedScan`:
  binary searches, or the SetId and small-value lookups, which narrow the rows
  to a range kept in table order.
- Otherwise equalities on an index's leading columns become an `IndexScan`,
  which reads rows in index order, so no table order is assumed after it. The
  table's indexes are found when the plan is loaded, as its columns are, so an
  index made after a pipeline was written is still used.

A `Filter` after the scan tests the rest, and a `WHERE` left with nothing to
test is dropped. Only predicates on columns read as the table stores them are
searched; one converted first is left to the `Filter`.

The other conjuncts are each typed as a program, which the `Filter` runs after
its predicates, one conjunct after another, through `KeepWhereTrue`
(`expression.cc`). Each program is computed as `EXTEND` would compute it, for
the rows the conjuncts before it kept, and keeps the rows where it is true.
`AND`, `OR` and `NOT` follow SQL's three-valued logic, as in any expression.
Every step of a conjunct is computed for every row it is given, so an overflow
in one part of an `OR` fails the query even on a row the other part keeps.

---

## `DISTINCT`

Code: `operations/distinct.cc`, `/src/trace_processor/core/exec/distinct.cc`

`DISTINCT` lowers to one streaming `Distinct`. A `GroupTable` holds the keys of
the rows kept so far; a row whose keys are already there is dropped by
narrowing the selection. Memory grows with the number of distinct rows, and
rows keep their order. A row can have at most 64 columns.

---

## `ORDER BY`

Code: `/src/trace_processor/core/exec/sort.cc`

`Sort` reads every row before outputting any. It encodes each row's keys into
one fixed-width record that compares as bytes, sorts the row indices by those
records, then copies the rows out in that order.

A string key is encoded as its rank among the strings of the rows, so it is
compared by contents, not by its id in the string pool. Ranks are only known
once every row is in, so string keys are encoded just before sorting. A key
from SQLite whose type is not known is converted to integers.

Lowering tracks the order rows are in. A single ascending key that a table
already keeps sorted, such as `ts` on `slice`, needs no `Sort`. A `Sort` that
nothing reads the order of, because a later stage sorts, groups or walks a tree
first, is removed. After a sort, the tree order is forgotten, so a later
`TREE ACCUMULATE` reorders the rows but keeps its node numbers.

---

## `LIMIT`

Code: `operations/limit.cc`, `/src/trace_processor/core/exec/limit.cc`

`LIMIT` lowers to one streaming `Limit`, which narrows each batch's selection.
It closes any open `Sort` before it, so `ORDER BY` is never removed from in
front of a `LIMIT`. Once it has kept `count` rows it takes no more input, so
nothing before it reads further than the rows it needs. Rows kept stay in their
order, so every known arrangement survives.

---

## `SELECT`, `EXTEND`, `DROP`, `RENAME`, `SET` and `AS`

Code: `/src/trace_processor/perfetto_sql/pipeline/operations/projection.cc`

These stages only exist while the pipeline compiles. They add no operators
and copy no data.

The compiler keeps the current row as a list of `RowColumn`s: a name, the
`ColumnId` holding its values, and whether it is `qualified_only`, meaning only
an alias finds it. Next to it is a list of aliases, each a copy of the row from
when it was set.

- `DROP` removes the columns of that name a bare name finds, and any alias of
  that name.
- `RENAME` changes the name of a column.
- `SET` points a column at another `ColumnId`, and removes any alias of that
  name.
- `EXTEND` adds columns at the end. A bare `*` is refused.
- `AS` drops `qualified_only` columns from the row, and replaces every alias
  with one for the row that is left.
- `SELECT` replaces the row with the listed columns and clears every alias. A
  bare `*` only takes columns that are not `qualified_only`. Every column it
  lists, including those from `<alias>.*`, can then be found by bare name.

`AGGREGATE`, `INTERVAL FLATTEN` and `INTERVAL FILL GAPS` also rebuild the row
and aliases. `INTERVALS FROM EVENTS` points the row's `dur` at its own, or adds
one, and leaves aliases alone.

When compiling ends, the columns of the row that are not `qualified_only`
become the pipeline's output. Pruning starts from those, and lowering maps each
to a column of the final batch. Reordering, duplicating, renaming or dropping
columns never copies data.
