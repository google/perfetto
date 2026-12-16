# PerfettoSQL Next: Analysis Operators Reference

**Authors:** @LalitMaganti

**Status:** Draft

**PR:** N/A

## Scope

This RFC is the operator reference for PerfettoSQL Next, motivated in RFC-0040.
The **analysis operators**: a closed set of pipe operators for relating data in
**time** (intervals), **structure** (trees), and **dependency** (graphs). They
extend PerfettoSQL's relational pipe operators (§4). The tree operators (§6) are
the RFC-0020 tree functions re-expressed as pipe stages.

## Notation

| notation    | meaning                                              |
| :---------- | :--------------------------------------------------- |
| `UPPERCASE` | a literal keyword                                    |
| _lowercase_ | a user-supplied element (expression, relation, name) |
| `[ ]`       | optional                                             |
| `{ }`       | a required group                                     |
| `\|`        | one of several alternatives                          |
| `, …`       | the preceding element may repeat, comma-separated    |

A **pipe operator** `|> OPERATOR …` transforms the rows from the preceding
stage. Reading order is execution order.

## Contents

1. [Data model](#1-data-model)
2. [Pipeline structure](#2-pipeline-structure)
3. [Shared grammar](#3-shared-grammar)
4. [Relational operators](#4-relational-operators)
5. [Interval operators](#5-interval-operators)
6. [Tree operators](#6-tree-operators)
7. [Graph operators](#7-graph-operators)
8. [Operator summary](#8-operator-summary)
9. [Future operator candidates](#9-future-operator-candidates)
10. [Out of scope](#10-out-of-scope)

---

## 1. Data model

**Interval and event rows.** An **interval row** has two distinguished `INT64`
columns, `ts` and `dur`, denoting `[ts, ts + dur)`; other columns are payload.
An **event row** has `ts` but no `dur`. Any relation exposing `ts`/`dur`
participates in interval operators.

`dur = -1` marks an interval which had not ended when the trace did, so where it
ends is not known. Every interval operator rejects such a row, as it does any
negative `ts` or `dur`. The query has to say what it means: drop the row with
`WHERE dur >= 0`, or give it an end such as `trace_end()`. The examples below
leave this step out.

**Trees and graphs: nodes + edges.** A tree and a graph are both a **node**
relation (rows with an `id` and payload) plus an **edge** relation. For a tree
the edges are each node's `parent_id`; for a graph they are `(src, dst)` pairs.
A tree is the acyclic single-parent case. Self-weight lives at _every_ node;
cumulative weight is the subtree sum. Internal ids are dense and never
user-synthesized.

A `slice` row is at once an interval (`ts`/`dur`) and a tree node
(`id`/`parent_id`), so interval and tree operators compose on the same rows.
Operators that transform a tree require the complete tree in the pipe;
`TREE FIND` reads the rows in the pipe and takes the tree as its operand (§6.1).

**Graphs reduce to trees.** A graph's only role is to be reduced to a tree (§7),
carrying node payload onto the result, after which the tree operators take over.

**Payload when a row is split.** A sub-row inherits the original payload. A
**property** (a state) is carried unchanged; a **measure** (bytes, energy, a
count) must be rescaled by an expression in a following `EXTEND`. The language
never infers which.

---

## 2. Pipeline structure

```
create_table :=
    "CREATE PERFETTO TABLE" name [ "(" schema ")" ] "AS" pipeline_expr ;

pipeline_expr := source { "|>" stage } ;
fork          := "FORK AS" name ;

create_macro :=
    "CREATE PERFETTO MACRO" name "(" [ macro_param { "," macro_param } ] ")"
    "RETURNS" "Pipeline" "AS" "(" pipeline_body ")" ;
macro_param  := name ( "TableOrSubQuery" | "ColumnName" | "Expr" ) ;
pipeline_body := pipeline_expr | { "|>" stage } ;
```

A named, materialized result uses the existing `CREATE PERFETTO TABLE ... AS`
statement with a pipeline expression as its body. Its optional schema validates
the output columns and types; it does not project or reorder them. A final stage
must therefore produce the declared columns, although their order is not
significant.

Every input carries an alias; columns are `alias.col`. An alias is always
written with `AS` (`FROM t AS x`, never `FROM t x`), so a keyword following a
relation, such as `PER`, is never taken for one.

**Kinds and consumption.** Every pipeline expression has a kind, one of
`Relation`, `Tree`, `Graph`, or `IntervalSet`, determined by its source and
stages. Typing is strict inside an expression: passing a `Graph` where an
interval operator expects an `IntervalSet` is an error. A pipeline expression
can appear anywhere a `SELECT` can. At that boundary, a non-`Relation` result
flattens to its underlying rows. There is no named pipeline object or standalone
pipe statement.

A reusable pipeline with its own source is an ordinary CTE:
`WITH name AS (pipeline_expr)`. It follows normal CTE scope and naming rules and
may reference earlier CTEs and base tables. `FORK AS name` instead names the
_current_ stream at that point so later stages can reference both that snapshot
and its subsequent transformations; the stream passes through unchanged.

For example, this preserves the unmerged intervals as `raw_states`, merges the
current stream, and then attaches every original interval contained by each
merged interval:

```sql
FROM thread_state
|> FORK AS raw_states
|> INTERVAL MERGE OVERLAPPING PER utid, state
   AGGREGATE COUNT(*) AS fragment_count
|> INTERVAL JOIN raw_states AS raw WITHIN BOUNDS PER utid
```

A CTE cannot replace this inline snapshot without repeating the pipeline prefix.

A **pipeline-valued macro** (`RETURNS Pipeline`) is a parameterized pipeline
fragment, the one way to parameterize a pipeline by an input _relation_. Its
parameters may be relations (`TableOrSubQuery`), columns (`ColumnName`) or
scalar expressions (`Expr`), referenced in the body as `$name`. Its body is
either a full `pipeline_expr` (with a source), invoked as a source,
`name!(args)`, or a tail of `|>` stages, invoked mid-pipe, `… |> name!(args)`.
It expands in place. This is how operations that take a relation argument (clip
to a caller-supplied window, an N-ary aggregation over a passed-in window) are
written without leaving the pipe surface.

---

## 3. Shared grammar

**`PER cols`** names the **lane**: rows interact only with rows of the same
lane, and each lane is processed independently. For the operators that collapse
rows (`FLATTEN`, `MERGE`), the lane is also part of the collapse key: rows
collapse only within a lane. Filtering the input to one lane, running the
operator and combining the results of every lane gives the same answer as
running it once.

`BY` on a tree operator is different. Its columns are what nodes are compared
on, and nodes with different values still interact: one can be the parent of the
other. Filtering a tree to one value of a `BY` column would break it.

```
per_clause := "PER" ( cols | "ROLLUP" "(" cols ")" ) ;
```

**`PER ROLLUP(a, b, …)`** runs the operator once per prefix of the key list,
`(a, b, …)`, …, `(a)`, `()`, and unions the results. It is the interval
counterpart of `GROUP BY ROLLUP` (§4) and is allowed only on the collapsing
operators (`FLATTEN`, `MERGE`); elsewhere it is an error. Rolled-up key columns
are null; `GROUPING(col)` is 1 where `col` is rolled up, telling a rolled-up
null from a genuine null key. Because the aggregate vocabulary is decomposable,
each level can be computed from the level below rather than from the input.

```
-- Concurrency per (server process, interface, method) and every level above.
FROM binder_txns
|> INTERVAL FLATTEN PER ROLLUP(server_process, interface, method)
   AGGREGATE COUNT(*) AS concurrency
```

**Anchor** (closed), an endpoint or extent of the current row or a named
relation:

```
anchor := ( "BEGIN" | "END" | "BOUNDS" ) [ "OF" rel ] ;
```

**Matching key** (closed), shared key columns, assumed equal on both sides,
never a predicate:

```
by_clause := "BY" cols ;
```

**Aggregate vocabulary** (closed), decomposable-only; carried by every operator
that collapses rows (`FLATTEN`, `MERGE OVERLAPPING`, `MERGE PATHS`,
`MERGE INTO PARENT`) and by `ACCUMULATE`:

```
agg := "COUNT" "(" "*" ")"
     | ( "SUM" | "MIN" | "MAX" | "AVG" ) "(" expr ")"
     | ( "ARG_MAX" | "ARG_MIN" ) "(" expr "," expr ")"
     | "GROUP_CONCAT" "(" expr ")" ;

agg_clause := "AGGREGATE" agg "AS" name { "," agg "AS" name } ;
```

**Key and merge.** Grouping rows by time or by structure comes as a pair of
stages which follow the same rule for which rows belong together:

- `KEY` keeps every row and adds its group's key. A tree stage also adds the parent's key.
- `MERGE` outputs one row per group. It is the matching `KEY` followed by an
  `AGGREGATE` grouped by the key, and also works out the group's own `ts` and
  `dur`, or `id` and `parent_id`.

| rule                          | keep the rows              | one row per group            |
| :---------------------------- | :------------------------- | :--------------------------- |
| overlap in time (§5.2)        | `INTERVAL KEY OVERLAPPING` | `INTERVAL MERGE OVERLAPPING` |
| same root-to-node path (§6.5) | `TREE KEY PATHS`           | `TREE MERGE PATHS`           |

Use `KEY` when the link from a row to its group is needed later. Keys are dense
ids, unique across the stage's output and meaningless outside it.

---

## 4. Relational operators

PerfettoSQL's relational pipe operators; syntax inspired by the GoogleSQL pipe
and query syntax, engine is SQLite. Each is a stage `|> OPERATOR …`, except
`FROM`.

| operator                                       | effect                                          |
| :--------------------------------------------- | :---------------------------------------------- |
| `FROM rel`                                     | start a pipeline from a table or subquery       |
| `WHERE expr`                                   | keep rows where `expr` is true                  |
| `SELECT cols`                                  | choose / compute the output columns             |
| `EXTEND expr AS name`                          | add computed columns, keeping the existing ones |
| `SET col = expr`                               | replace a column's value                        |
| `DROP col, …`                                  | remove columns                                  |
| `RENAME col AS name`                           | rename columns                                  |
| `DISTINCT`                                     | deduplicate rows                                |
| `AGGREGATE agg AS name [ GROUP BY cols ]`      | group and aggregate                             |
| `ORDER BY cols [ ASC \| DESC ]`                | sort                                            |
| `LIMIT n [ OFFSET m ]`                         | take a prefix of rows                           |
| `JOIN rel ON expr` / `USING (cols)`            | value join                                      |
| `UNION` / `INTERSECT` / `EXCEPT` `[ ALL ] (…)` | set operations                                  |

`AGGREGATE` and `OVER` are SQLite aggregation, distinct from the closed
`agg_clause` (§3) of the collapsing analysis operators. Window functions are
written inline in `SELECT` and `EXTEND`; there is no window stage.

`AGGREGATE … GROUP BY cols` outputs the `GROUP BY` columns first (in order),
then the named aggregates (in order), the GoogleSQL-pipe contract. So a
following `|> SELECT <those same columns, same order>` is a no-op; a `SELECT` is
only needed to rename, reorder, compute, or drop columns.

`GROUP BY ROLLUP(cols)` groups by each prefix of `cols` and unions the results,
with `GROUPING(col)` marking rolled-up columns, as in GoogleSQL. `GROUPING SETS`
and `CUBE` are not supported: every known use is a hierarchy, which `ROLLUP`
covers and which keeps the result a tree.

A `GROUP BY` entry is `expr [ AS name ]`. A key appears only in `GROUP BY`,
never restated in the body; anything functionally determined by a key is itself
a key (`GROUP BY c.cpu, c.idle + 1 AS state`).

Every body expression must be an aggregate, no bare columns. For a value
constant within the group use `ANY_VALUE(col)`; for a value from the row at an
extremum use `ARG_MAX(ordering, value)` / `ARG_MIN(ordering, value)` (not
`ANY_VALUE`, which picks an arbitrary row). These are available wherever SQLite
aggregation is.

### Raw SQL stage

When no operator expresses what is needed, a raw-SQL stage transforms the
current stream like any other stage, reading its input through the `@input`
handle. This is the boundary with no cliff edge: dropping to SQL is an ordinary
stage, not a mode switch.

```
FROM slice
|> WHERE name GLOB 'm*'
|> SQL (
     SELECT *, ROW_NUMBER() OVER (PARTITION BY name ORDER BY ts) AS rn
     FROM @input
   )
|> WHERE rn = 1
```

`@input` is the only sigil in the language and is available only inside a raw
SQL stage. The exact keyword for the stage is not yet fixed.

---

## 5. Interval operators

### 5.1 Sources

#### `INTERVAL INTERSECTION OF` / `UNION OF`

```
source := "INTERVAL" ( "INTERSECTION" | "UNION" ) "OF" "(" rel { "," rel } ")" [ "PER" cols ] ;
```

`INTERSECTION OF` emits a fragment over each region where **all** inputs
overlap; `UNION OF` over each region where **any** input covers. They are the
inner and full-outer forms of one operation: both co-fragment the operands side
by side, cutting at every operand's boundaries, and each output fragment carries
every operand's columns.

- **Absent operands.** Under `UNION OF`, an operand absent from a fragment has
  its columns null, including its own `alias.ts`. A row without a `ts` covers
  no time, so `alias.ts IS NOT NULL` is exactly where the operand is present,
  telling a genuine null apart from absence.
- **Self-overlap.** Where several rows of one operand cover a region, one
  fragment is emitted per combination of rows, as in a join. A region covered
  by `a1` and `a2` and no row of `b` is `(a1, null)` and `(a2, null)`.
- **Lanes.** Under `PER`, `INTERSECTION OF` emits nothing for a lane missing
  from any operand; `UNION OF` emits fragments for a lane present in any.

`UNION OF` is not relational `UNION`, which stacks rows, nor the union of
coverage, which is `UNION ALL` followed by `INTERVAL MERGE OVERLAPPING`.

```
WITH cpu_residency AS (
  INTERVAL INTERSECTION OF (cpu_freq AS f, cpu_idle AS i) PER cpu
  |> AGGREGATE SUM(dur) AS ns GROUP BY cpu, f.freq, i.state
)
SELECT * FROM cpu_residency;
```

#### `INTERVALS FROM EVENTS`

```
source := "INTERVALS FROM EVENTS" rel [ "PER" cols ] [ "STOP" rel ]
          [ "KEEPING LAST OPEN" | "CLOSING LAST AT" "(" expr ")" ] ;
```

Each event opens an interval closed by the next event in its lane (or a `STOP`
event). The final open interval is retained with `dur = -1`
(`KEEPING LAST OPEN`) or closed at `CLOSING LAST AT (expr)`; the `expr` may
reference the lane's columns (e.g. a per-process end). Use `CLOSING LAST AT` if
another interval operator follows, as those reject `dur = -1` (§1).

Events are **not** coalesced, a run of equal-valued samples yields one interval
each; collapse them with a following `INTERVAL MERGE OVERLAPPING` (§5.2) with
`value` added to the `PER` columns, which carries those columns through. Each
interval carries its _opening_ event's payload; the closing event's columns (a
transition reason, the next value, a delta) are the next event's, reached with
§4 windowing over lane order.

```
INTERVALS FROM EVENTS cpu_freq_events PER cpu CLOSING LAST AT (trace_end())
|> EXTEND value - LAG(value) OVER (PARTITION BY cpu ORDER BY ts) AS delta
```

### 5.2 Reshaping

#### `INTERVAL SPLIT`

```
stage := "|>" "INTERVAL SPLIT" rel "AS" alias [ "PER" cols ] ;
```

Cuts each current row at the operand intervals' boundaries, one sub-interval per
piece, attaching the operand's columns (null where no operand is present).
Lossless, the sub-intervals tile the original.

```
FROM slice AS s
|> INTERVAL SPLIT thread_state AS st PER utid
|> AGGREGATE SUM(dur) AS dur GROUP BY s.id, st.state;
```

#### `INTERVAL SUBTRACT`

```
stage := "|>" "INTERVAL SUBTRACT" rel [ "PER" cols ] ;
```

Removes the operand's coverage; the pieces _outside_ the operand survive.

#### `INTERVAL FILL GAPS`

```
stage := "|>" "INTERVAL FILL GAPS WITH" rel [ "PER" cols ] ;
```

Lays the current stream over a background `rel`: every input row passes through
unchanged, and each span of `rel` the stream does not cover becomes a filler
row carrying that `rel` row's payload. `rel` is both the extent to cover and the
value to cover it with; there is no built-in extent, so the caller names it
(`trace_bounds`, a UI window, a per-lane span).

- **Payload.** Filler columns are matched to the stream's by name. A stream
  column absent from `rel` is null on fillers; a `rel` column absent from the
  stream is added, null on input rows (so `TRUE AS filled` in `rel` marks the
  fillers). A type mismatch is an error.
- **Lanes.** If `rel` has the `PER` columns, the lanes are `rel`'s, so a lane
  with no input rows is still filled. Otherwise every `rel` row applies to every
  lane of the stream.
- **Background.** `rel` may hold several intervals per lane with different
  payloads; a gap takes whichever background is live there. `rel` must not
  self-overlap within a lane.
- **Fixed behaviour.** Input rows are never cut, and may overlap each other. No
  zero-width fillers are emitted. Input outside `rel` passes through: filling
  never clips.

For the gaps _alone_, subtract the stream from the background with
`INTERVAL SUBTRACT`.

```
-- Per-thread power, 0 mW whenever the thread is not running.
FROM thread_estimates
|> INTERVAL FILL GAPS WITH (FROM trace_bounds |> EXTEND 0 AS mw) PER utid

-- Every CPU, including those never hotplugged, online unless known otherwise.
FROM cpu_hotplug_offline
|> INTERVAL FILL GAPS WITH (
     FROM cpu
     |> SELECT cpu, trace_start() AS ts, trace_dur() AS dur, FALSE AS offline
   ) PER cpu
```

#### `INTERVAL FLATTEN`

```
stage := "|>" "INTERVAL FLATTEN" [ per_clause ] agg_clause ;
```

Cuts a self-overlapping set at every internal boundary into disjoint segments
and collapses the rows live in each segment into one row via `agg_clause`. Emits
nothing over uncovered time (follow with `FILL GAPS` for an explicit zero).

Output is `ts`, `dur`, the `PER` columns, then the aggregates; every other
column is dropped. This is the §4 `AGGREGATE … GROUP BY` contract with the
segment as an implicit extra key: FLATTEN is a self-`SPLIT` within each lane
followed by that aggregation, fused so the fragments are never materialized.

```
FROM slices
|> INTERVAL FLATTEN PER cpu
   AGGREGATE COUNT(*) AS concurrency, ARG_MAX(depth, name) AS deepest;
```

#### `INTERVAL KEY` / `MERGE OVERLAPPING`

```
stage := "|>" "INTERVAL KEY OVERLAPPING" [ "PER" cols ] "AS" name
       | "|>" "INTERVAL MERGE OVERLAPPING" [ per_clause ] agg_clause ;
```

Two intervals of a lane are in the same group when they overlap or abut, directly
or through other intervals of the lane. A group covers one unbroken span of time.

`KEY OVERLAPPING` adds the group's key as `name`. `MERGE OVERLAPPING` outputs
`ts` and `dur` covering the group, the `PER` columns, then the aggregates; every
other column is dropped.

The `PER` columns decide what the groups mean:

```
-- When each thread has any state at all.
FROM thread_state
|> INTERVAL MERGE OVERLAPPING PER utid AGGREGATE COUNT(*) AS states;

-- Runs of the same state: back-to-back intervals merge until the state changes.
FROM thread_state
|> INTERVAL MERGE OVERLAPPING PER utid, state AGGREGATE COUNT(*) AS fragments;
```

A gap always ends a group, even when the intervals on both sides agree, so the
output never covers time no input did. To bridge gaps, fill them first with
`FILL GAPS`.

#### `INTERVAL SET BOUNDS`

```
stage := "|>" "INTERVAL SET BOUNDS" "BEGIN AT" expr ( "END AT" expr | "FOR" expr ) [ "PER" cols ] ;
```

Replaces `ts`/`dur` with new bounds from payload expressions.

```
FROM binder AS b
|> INTERVAL SET BOUNDS BEGIN AT b.client_ts END AT b.server_ts
```

#### `INTERVAL QUANTIZE`

```
stage := "|>" "INTERVAL QUANTIZE" width [ "ALIGNED TO" ( "TRACE START" | "ZERO" | expr ) ] [ "PER" cols ] ;
```

Cuts rows into fixed-width buckets (splitting at boundaries) and tags each piece
with a `bucket` column. `ALIGNED TO` sets the origin (default `TRACE START`).

```
FROM sched
|> INTERVAL QUANTIZE 100ms PER cpu
|> AGGREGATE SUM(dur) AS cpu_ns GROUP BY cpu, bucket;
```

### 5.3 Matching

The relationship phrase:

```
relationship := "OVERLAPPING" "BOUNDS"
              | "COVERING" ( "BEGIN" | "END" | "BOUNDS" )
              | "WITHIN"   "BOUNDS" ;
```

`COVERING`, the operand covers my point/extent; `WITHIN`, the operand lies
inside my extent; `OVERLAPPING`, the operand overlaps my extent. A dur-less
event row is a zero-width point, so `COVERING BEGIN` matches the operand
containing it.

#### `INTERVAL JOIN`

```
stage := "|>" [ "LEFT" ] "INTERVAL JOIN" rel "AS" alias relationship [ "PER" cols ] ;
```

Attaches matched operand columns without changing the current rows' bounds;
multiplies per match. `LEFT` keeps unmatched rows.

```
FROM frames AS f
|> INTERVAL JOIN cujs AS c COVERING BOUNDS
```

#### `INTERVAL FIND`

```
stage := "|>" [ "LEFT" ] "INTERVAL FIND" rel "AS" alias
         ( "STARTING" | "ENDING" ) ( "AFTER" | "BEFORE" ) anchor
         [ "WITHIN" dur ] [ "PER" cols ] ;
```

Attaches the single operand row nearest in the given direction. At most one
matches; `LEFT` yields nulls when none does. `WITHIN dur` bounds the search, the
nearest within the tolerance, otherwise no match.

```
FROM input_events AS i
|> LEFT INTERVAL FIND frames   AS f STARTING AFTER END
|> LEFT INTERVAL FIND presents AS p STARTING AFTER END OF f
|> EXTEND p.ts - i.ts AS latency;
```

#### `INTERVAL KEEP IF` / `DROP IF`

```
stage := "|>" "INTERVAL" ( "KEEP" | "DROP" ) "IF" relationship rel ;
```

The temporal semijoin / antijoin. Matching is against the operand's merged
coverage, so a row related to several operand intervals survives once.

```
FROM slice
|> INTERVAL KEEP IF OVERLAPPING BOUNDS janks
```

---

## 6. Tree operators

The tree operators are RFC-0020's tree functions re-expressed as pipe stages.
`TREE ACCUMULATE UP/DOWN` is `tree_propagate_up/down`; `TREE MERGE PATHS` is
`tree_merge_siblings`, and with `ORDER BY` is
`tree_merge_siblings_ordered`; `TREE MERGE INTO PARENT` is
`tree_merge_into_parent`; `TREE INVERT` is `tree_invert`; `tree_filter` is
`TREE REPARENT` followed by `WHERE` (§6.1). `FIND`, `CONTRACT`, `ABSORB`,
`PRUNE`, `REPARENT`, `KEY PATHS`, and `EXPAND` are new.

### 6.1 Transforms and finds

Tree operators come in two kinds.

**Transforms** output a tree: the reshapes (§6.3), reparent (§6.4), `KEY PATHS`
and the folds (§6.5-6.6), `INVERT` (§6.7), `ACCUMULATE` (§6.8), and `EXPAND`
(§6.9). The complete tree is in the pipe, and any relation argument is a
selection of its nodes. A `parent_id` with no row of that `id` is an error.

**Finds** use the tree as a means to an end and output the rows they were given:
`TREE FIND` (§6.2). The pipe holds the rows of interest, usually filtered, and
the tree is the operand, as the operand is for `INTERVAL FIND`.

To remove nodes and keep a complete tree, reparent onto the nodes being kept,
then filter:

```
FROM slice
|> TREE REPARENT TO NEAREST ANCESTOR IN (FROM slice |> WHERE name GLOB 'foo*')
|> WHERE name GLOB 'foo*'
```

`TREE CONTRACT` removes nodes the same way and charges their measures to the
parent.

**Measures and properties.** Columns named in a fold's `agg_clause` are
**measures**: they relocate to the operator's destination (parent, self, or
merge target) and combine by the stated agg. Every unnamed column is a
**property**: it stays unchanged with its node. Inserts (`EXPAND`) carry no
`agg_clause`, new nodes are zero unless valued by their source relation, and
`CHARGE` moves one measure to the far end. A scalar can be folded together but
never split apart, so any operation that fans a measure out happens at
construction, before aggregation.

### 6.2 Find

```
stage := "|>" [ "LEFT" ] "TREE FIND" rel "AS" alias
         ( "NEAREST ANCESTOR" [ "OR SELF" ] "WHERE" expr
         | "NEAREST DESCENDANT" [ "OR SELF" ] "WHERE" expr [ "ORDER BY" cols ] ) ;
```

Attaches the nearest ancestor or descendant of each row in the pipe for which
`expr` holds, the tree twin of `INTERVAL FIND`. `rel` is the complete tree, and
rows in the pipe are located in it by `id`. `expr` reads the candidate through
`alias`. `OR SELF` also considers the row itself. At most one node matches, so
rows never multiply; `LEFT` yields nulls when none does.

A node can have several nearest descendants, at the same distance. `ORDER BY`
picks the first of them; without it, or if it also ties, which one is picked is
unspecified. A node has one nearest ancestor, so `ANCESTOR` takes no `ORDER BY`.

Finding is also how rows are kept or dropped by their position in a tree:

```
-- Slices at or below a doFrame.
FROM slice AS s
|> TREE FIND slice AS a NEAREST ANCESTOR OR SELF WHERE a.name = 'doFrame'

-- Slices on the path to a doFrame.
FROM slice AS s
|> TREE FIND slice AS d NEAREST DESCENDANT OR SELF WHERE d.name = 'doFrame'

-- Long slices with no doFrame above them.
FROM slice AS s
|> WHERE dur > 1000
|> LEFT TREE FIND slice AS a NEAREST ANCESTOR WHERE a.name = 'doFrame'
|> WHERE a.id IS NULL

-- For each binder transaction, its longest nearest lock contention slice.
FROM slice AS s
|> WHERE name = 'binder transaction'
|> TREE FIND slice AS d NEAREST DESCENDANT
   WHERE d.name GLOB 'Lock contention*' ORDER BY d.dur DESC
```

### 6.3 Reshapes

```
stage := "|>" "TREE" ( "CONTRACT" | "ABSORB" ) "AT" rel agg_clause
       | "|>" "TREE PRUNE AT" rel ;
```

`AT rel` selects the nodes (by `id`). `CONTRACT` removes each, reparents its
children up, and charges its measures to the parent. `ABSORB` keeps each, drops
its subtree, and folds the descendant measures into self. `PRUNE` removes each
node and its whole subtree; its measures are discarded, so it takes no
`agg_clause`.

```
FROM slice
|> TREE CONTRACT AT (SELECT id FROM slice WHERE name GLOB '*__internal*')
   AGGREGATE SUM(self_dur) AS self_dur
```

### 6.4 Reparent

```
stage := "|>" "TREE REPARENT TO NEAREST ANCESTOR IN" rel ;
```

Row-preserving: every node survives with its payload and only `parent_id`
changes. Each node's parent becomes its nearest strict ancestor that is in
`rel`, the marker set, yielding a forest with one subtree per marker. Passing the
boundary markers of a key column recovers a partition-by-group.

### 6.5 Key and merge paths

```
stage := "|>" "TREE KEY PATHS BY" cols [ "ORDER BY" cols ] "AS" "(" name "," name ")"
       | "|>" "TREE MERGE PATHS BY" cols [ "ORDER BY" cols ] agg_clause ;
```

Both stages key every node by its root-to-node path of `cols`: two nodes get the
same key when their parents have the same key and they agree on `cols`. Roots
are keyed by `cols` alone. Nodes with the same key need not be siblings in the
input: the children of two same-key parents can share a key.

`KEY PATHS BY cols AS (key, parent_key)` is row-preserving. It adds two
properties to every node: its own key as `key` and its parent's key as
`parent_key`, null for a root. Keys are dense ids scoped to the stage's output.
The key is an ordinary column: later stages can filter on it, join on it, or
aggregate by it.

`MERGE PATHS BY cols` outputs one node per key, combining payloads via
`agg_clause`, taking a tree of callstacks to a tree keyed by name path (a
flamegraph). The output is the node's key as `id`, its parent's as `parent_id`,
`cols`, then the aggregates; every other column is dropped.

**`ORDER BY`** makes position matter, as it does in a window. Without it, the
children under one parent key are a set, and all those which agree on `cols` get
the same key. With it, they are a sequence in that order, and only neighbours
which agree do. The children of every node with that parent key are ordered
together, and roots are ordered among themselves. How ties are ordered is
unspecified.

For children `A, A, B, A` of one parent, in that order:

| stage                              | nodes under the parent |
| :--------------------------------- | :--------------------- |
| `MERGE PATHS BY name`              | `A` ×3, `B`            |
| `MERGE PATHS BY name ORDER BY ts`  | `A` ×2, `B`, `A`       |

```
FROM callstacks
|> TREE MERGE PATHS BY name AGGREGATE SUM(self_weight) AS self_weight
|> TREE ACCUMULATE UP SUM(self_weight) AS total;
```

```
-- Each heap object tagged with its path of classes.
CREATE PERFETTO TABLE heap_object_paths AS
GRAPH BFS TREE NODES heap_objects EDGES heap_refs FROM gc_roots
|> TREE KEY PATHS BY class_name, heap_type AS (path_id, parent_path_id);

-- One row per path.
CREATE PERFETTO TABLE heap_paths AS
FROM heap_object_paths
|> AGGREGATE SUM(self_size) AS self_size, COUNT(*) AS self_count
   GROUP BY path_id AS id, parent_path_id AS parent_id, class_name, heap_type;

-- The paths which start a recursive run: their class differs from their
-- parent's.
CREATE PERFETTO TABLE heap_run_starts AS
FROM heap_paths AS c
|> LEFT JOIN heap_paths AS p ON p.id = c.parent_id
|> WHERE p.id IS NULL OR p.class_name != c.class_name
|> SELECT c.id;

-- Every path now hangs off the start of a run.
CREATE PERFETTO TABLE heap_runs AS
FROM heap_paths
|> TREE REPARENT TO NEAREST ANCESTOR IN heap_run_starts;

-- The starts of runs form a complete tree. Keying it names the class tree's
-- nodes.
CREATE PERFETTO TABLE heap_class_nodes AS
FROM heap_runs
|> JOIN heap_run_starts USING (id)
|> TREE KEY PATHS BY class_name, heap_type AS (node_id, parent_node_id);

-- The class tree. A path which doesn't start a run belongs to its run's node.
CREATE PERFETTO TABLE heap_class_tree AS
FROM heap_runs AS r
|> LEFT JOIN heap_class_nodes AS own ON own.id = r.id
|> JOIN heap_class_nodes AS n ON n.id = coalesce(own.id, r.parent_id)
|> AGGREGATE SUM(r.self_size) AS self_size, SUM(r.self_count) AS self_count
   GROUP BY n.node_id, n.parent_node_id, n.class_name, n.heap_type;
```

### 6.6 Merge into parent

```
stage := "|>" "TREE MERGE INTO PARENT BY" cols [ "INDIRECT" ] agg_clause ;
```

Collapses a node into a same-key parent, combining payloads via `agg_clause`.
`INDIRECT` also folds intermediary frames between two occurrences.

Collapsing can leave several nodes with the same path, so a following
`MERGE PATHS` (§6.5) unifies them: `A → A → B` next to `A → B` leaves two `B`s
under one `A`.

```
FROM callstacks
|> TREE MERGE INTO PARENT BY name AGGREGATE SUM(self_weight) AS self_weight
|> TREE MERGE PATHS BY name AGGREGATE SUM(self_weight) AS self_weight
```

### 6.7 Invert

```
stage := "|>" "TREE INVERT" ;
```

Flips leaves and roots.

### 6.8 Accumulate

```
stage := "|>" "TREE ACCUMULATE" ( "UP" | "DOWN" ) agg "AS" name { "," agg "AS" name } ;
```

Row-preserving; one value per node. `UP` aggregates each node's **subtree**
(cumulative) using the decomposable aggregates of §3. `DOWN` aggregates each
node's **root-path**, the ordered chain root→node, and so additionally admits
the ordered-path reductions `FIRST` / `LAST` (e.g. inherit the nearest non-null
ancestor's value); `UP` cannot, because a subtree has no order.

```
FROM slice
|> TREE ACCUMULATE UP SUM(self_dur) AS total;
```

### 6.9 Tree expansion

```
stage := "|>" "TREE EXPAND" ( "UP" | "DOWN" ) rel "BY" cols [ "ORDER BY" cols ]
         [ "CHARGE" cols "TO" ( "LEAF" | "ROOT" ) ] ;
```

Inserts a keyed sub-structure `rel` above (`UP`) or below (`DOWN`) each matched
node; `rel` carries its own internal `parent_id`, so its shape is free, a chain,
a flat layer (the former `ATTACH`), or any forest. The matched node survives at
its end (leaf-ward for `UP`, root-ward for `DOWN`) and its existing subtree
reconnects at the far end. Inserted nodes are zero unless `rel` values them.

`CHARGE cols TO ( LEAF | ROOT )` migrates the named measures from the matched
node to the far end the insertion created: `DOWN` admits only `TO LEAF`, `UP`
only `TO ROOT`, the other pairing is an error. It is well-defined only when the
far end is a single node (a chain); a fan-out has no single target, so those
measures must be valued in `rel` instead.

```
-- Inline expansion: each callsite becomes a chain of inline frames,
-- its self charged to the deepest frame.
FROM stack_profile_callsite
|> FORK AS callsites
|> … build the callstack tree …
|> TREE EXPAND DOWN (FROM callsites |> … derive inline frames …)
   BY callsite_id ORDER BY inline_depth CHARGE self TO LEAF
```

---

## 7. Graph operators

A graph is reduced to a tree, which the tree operators then analyze.

```
source := "GRAPH" ( "DFS" | "BFS" | "DOMINATOR" ) "TREE"
          "NODES" rel "EDGES" rel "FROM" rel ;
```

| operator               | tree built                                       |
| :--------------------- | :----------------------------------------------- |
| `GRAPH DFS TREE`       | depth-first spanning tree from the seeds         |
| `GRAPH BFS TREE`       | breadth-first / shortest-hop tree from the seeds |
| `GRAPH DOMINATOR TREE` | dominator tree from the roots                    |

`NODES rel` carries node payload onto the tree; `EDGES rel` is the `(src, dst)`
relation; `FROM rel` is the seeds. `DOMINATOR` accepts a multi-row `FROM` (a
forest of roots, e.g. GC roots): a virtual super-root is inserted over them and
stripped from the result, so no id is user-synthesized. `DFS` and `BFS` give the
same node-set, different trees; that shared node-set **is** the set reachable
from the seeds. All three dedup; ties are broken by node `id` so the tree is
deterministic.

A _single-hop_ neighbour lookup over an edge relation is a plain §4 `JOIN` on
`EDGES`, not a graph operator; only transitive reduction lives here.

```
-- Heap retained size
GRAPH DOMINATOR TREE NODES heap_objects EDGES heap_refs FROM gc_roots
|> TREE ACCUMULATE UP SUM(self_size) AS retained;
```

---

## 8. Operator summary

| operator                                | family           | effect                                            |
| :-------------------------------------- | :--------------- | :------------------------------------------------ |
| `INTERVAL INTERSECTION OF` / `UNION OF` | interval source  | combine N coverages (all / any)                   |
| `INTERVALS FROM EVENTS`                 | interval source  | events → intervals                                |
| `INTERVAL FILL GAPS`                    | interval reshape | fill uncovered spans from a background            |
| `INTERVAL SPLIT`                        | interval reshape | fragment at operand boundaries; lossless          |
| `INTERVAL SUBTRACT`                     | interval reshape | keep the non-operand pieces                       |
| `INTERVAL FLATTEN`                      | interval reshape | resolve self-overlap; collapse each segment       |
| `INTERVAL KEY OVERLAPPING`              | interval key     | tag each interval with its unbroken span          |
| `INTERVAL MERGE OVERLAPPING`            | interval reshape | one interval per unbroken span                    |
| `INTERVAL SET BOUNDS`                   | interval reshape | re-anchor `ts`/`dur` from payload                 |
| `INTERVAL QUANTIZE`                     | interval reshape | fixed-width buckets                               |
| `INTERVAL JOIN`                         | interval match   | attach matched; multiplies                        |
| `INTERVAL FIND`                         | interval match   | attach the one nearest                            |
| `INTERVAL KEEP IF` / `DROP IF`          | interval match   | semijoin / antijoin                               |
| `TREE FIND`                             | tree match       | attach the one nearest ancestor / descendant      |
| `TREE CONTRACT` / `ABSORB`              | tree reshape     | fold a node up / fold its subtree in              |
| `TREE PRUNE`                            | tree reshape     | drop node and its subtree                         |
| `TREE REPARENT`                         | tree reparent    | reparent to nearest marker ancestor               |
| `TREE KEY PATHS`                        | tree key         | tag each node with its path key                   |
| `TREE MERGE PATHS`                      | tree fold        | one node per path key (build a flamegraph)        |
| `TREE MERGE INTO PARENT`                | tree merge       | collapse recursion                                |
| `TREE INVERT`                           | tree reorient    | flip leaves ↔ roots                               |
| `TREE ACCUMULATE UP` / `DOWN`           | tree aggregate   | subtree / root-path fold                          |
| `TREE EXPAND UP` / `DOWN`               | tree construct   | insert a keyed sub-structure; charge to far end   |
| `GRAPH DFS / BFS / DOMINATOR TREE`      | graph source     | reduce a graph to a tree                          |

---

## 9. Future operator candidates

- **Weighted / longest path** (e.g. scheduling critical path), currently a
  specialized stdlib primitive, not a `GRAPH … TREE` operator.
- **Property propagation** across grafted or joined trees.
- **From a fold's output back to its input**, such as the rows behind one node
  of a flamegraph built with `MERGE PATHS`. A tree built with `KEY PATHS`, like
  the class tree in §6.5, keeps this through its keys.
- **Interval `OVERLAY`**, priority/z-order compositing (a higher lane replaces a
  lower one on overlap, both survive outside); `MERGE` cannot hole-punch. The
  two-layer case, a stream over a background, is `FILL GAPS` (§5.2).
- **Mid-pipe clip** to a window or operand extent (`INTERSECTION OF` is a source
  only); cross-lane bounds and greedy start↔end stream pairing.

---

## 10. Out of scope

These belong to §4 relational operators or the host language, not the analysis
families:

- **Wide pivot**, long-form series → one column per value (`battery`,
  `runnable`): §4 conditional aggregation; SQLite has no `PIVOT`.
- **Neighbour / delta / rate** over a lane: §4
  `LAG`/`LEAD … OVER (PARTITION BY lane ORDER BY ts)`.
- **Single-hop graph neighbour**: a §4 `JOIN` on the edge relation (§7).
- **Non-decomposable window reductions**, runtime table-name dispatch, scalar
  pipelines, and native `__intrinsic_*` escape hatches.
