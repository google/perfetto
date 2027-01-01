# PerfettoSQL Pipe Syntax Reference

> **Warning:** Pipe syntax is **experimental and unstable**. Do **not** rely on
> it in dashboards, scripts, or production queries. Anything can and will break
> without notice. Outside the PerfettoSQL standard library, enable it on a
> connection with `PERFETTO PRAGMA pipelines = 1;`.

Related pages:

- [Getting Started with PerfettoSQL Pipe Syntax](/docs/analysis/perfetto-sql-pipe-getting-started.md)
- [Migrating to PerfettoSQL Pipe Syntax](/docs/analysis/perfetto-sql-pipe-migration.md)
- [PerfettoSQL Pipe Operator Implementation Notes](/docs/design-docs/perfetto-sql-pipelines.md)

---

## Pragma and Statement Forms

### `PERFETTO PRAGMA pipelines` {#perfetto-pragma-pipelines}

Turns pipe syntax on or off for the connection. The standard library can always
use it.

```sql
PERFETTO PRAGMA pipelines = 1;  -- On
PERFETTO PRAGMA pipelines = 0;  -- Off
```

The value must be a non-negative integer literal; any value other than `0`
turns pipelines on. The pragma name is case-sensitive.

### Top-level forms

A pipeline can be a statement on its own, or the body of a `PERFETTO TABLE`:

```sql
<pipeline>;

CREATE [OR REPLACE] PERFETTO TABLE <table_name> [(<schema>)] AS
<pipeline>;
```

It cannot yet be the body of a view, function or `WITH` clause, or appear inside
a subquery.

A `<pipeline>` is a source followed by any number of stages:

```railroad pipeline
Diagram(
  NonTerminal('source-clause'),
  ZeroOrMore(Sequence(Terminal('|>'), NonTerminal('stage'))))
```

- `|>` must be written with no space between `|` and `>`.
- `TREE`, `ACCUMULATE`, `UP`, `DOWN`, `INTERVAL`, `INTERVALS`, `INTERSECTION`,
  `FLATTEN`, `FILL`, `GAPS`, `EVENTS`, `KEEPING`, `OPEN`, `CLOSING`,
  `AGGREGATE`, `PER`, `EXTEND`, `GRAPH`, `BFS`, `DFS`, `DOMINATOR`, `NODES` and
  `EDGES` are not reserved, so they can still be used as names in SQL.
- An alias always needs `AS`: `FROM slice AS s`, not `FROM slice s`.

A `<source-clause>` is [`FROM`](#from),
[`INTERVAL INTERSECTION OF`](#interval-intersection-of) or
[`GRAPH ... TREE`](#graph-tree). A `<stage>` is one of:

```railroad stage
Diagram(Choice(0,
  Link(Terminal('WHERE'), '#where'),
  Link(Terminal('DISTINCT'), '#distinct'),
  Link(Terminal('ORDER BY'), '#order-by'),
  Link(Terminal('LIMIT'), '#limit'),
  Link(Terminal('LIMIT ... PER'), '#limit-per'),
  Link(Terminal('INTERVAL FLATTEN'), '#interval-flatten'),
  Link(Terminal('INTERVAL RESAMPLE'), '#interval-resample'),
  Link(Terminal('INTERVAL FILL GAPS'), '#interval-fill-gaps'),
  Link(Terminal('INTERVAL KEY OVERLAPPING'), '#interval-key-overlapping'),
  Link(Terminal('INTERVAL MERGE OVERLAPPING'), '#interval-merge-overlapping'),
  Link(Terminal('INTERVALS FROM EVENTS'), '#intervals-from-events'),
  Link(Terminal('TREE ACCUMULATE'), '#tree-accumulate'),
  Link(Terminal('TREE KEY PATHS'), '#tree-key-paths'),
  Link(Terminal('TREE MERGE PATHS'), '#tree-merge-paths'),
  Link(Terminal('AGGREGATE'), '#aggregate'),
  Link(Terminal('SELECT'), '#select'),
  Link(Terminal('EXTEND'), '#extend'),
  Link(Terminal('DROP'), '#drop'),
  Link(Terminal('RENAME'), '#rename'),
  Link(Terminal('SET'), '#set'),
  Link(Terminal('AS'), '#as')))
```

### Shared rules

A `<source>` is a table or a subquery, with an optional alias:

```railroad source
Diagram(
  Choice(0,
    NonTerminal('table-name'),
    Sequence(Terminal('('), NonTerminal('select-stmt'), Terminal(')'))),
  Optional(Sequence(Terminal('AS'), NonTerminal('alias'))))
```

A `<column>` can be qualified by an alias:

```railroad column
Diagram(Optional(Sequence(NonTerminal('alias'), Terminal('.'))), NonTerminal('name'))
```

A `<per-clause>` lists the columns that split rows into groups:

```railroad per-clause
Diagram(Terminal('PER'), OneOrMore(NonTerminal('column'), Terminal(',')))
```

A column listed again groups nothing new and is output once.

### Limits

- A pipeline outputs at most 256 columns.
- Every column of a source must have a distinct name made of letters, digits
  and `_`, not starting with a digit. This holds even for columns a later stage
  drops:
  - A column with no name, such as `SELECT 1 + 1`, fails with `expected every
    column to have a name, but column <n> has none: give it one with AS`.
  - A name which is not a valid identifier fails with `expected every column
    to have a valid name, but '<name>' is not one: give it one with AS`.
  - Two columns with one name fail with `expected distinct column names, but
    there are two named '<name>'`.

---

## Sources

### `FROM` {#from}

```railroad
Diagram(Terminal('FROM'), NonTerminal('source'))
```

- `<table-name>` is a table, a view, or a macro which expands to one. A
  schema-qualified name such as `main.t` is not supported.
- `<select-stmt>` is any SQL `SELECT`.
- **Qualifiers:** `FROM slice` lets columns be written `slice.<col>`.
  `FROM slice AS s` makes that `s.<col>` instead. An unaliased subquery has no
  qualifier until a later `|> AS <alias>`.

### `INTERVAL INTERSECTION OF` {#interval-intersection-of}

Finds where intervals from two or more sources overlap:

```railroad
Diagram(
  Terminal('INTERVAL'), Terminal('INTERSECTION'), Terminal('OF'),
  Terminal('('), OneOrMore(NonTerminal('source'), Terminal(',')), Terminal(')'),
  Optional(NonTerminal('per-clause')))
```

#### Requirements

- At least two sources.
- Each source has its own alias. A table name is its own alias; a subquery
  needs `AS <alias>`.
- Every source has `ts` and `dur`, and every `PER` column. `PER` names them
  without an alias.

#### Output

One row is produced for each region `[ts, ts + dur)` where a row of every
source overlaps, among rows that agree on the `PER` columns.

| Column | Found by bare name | Found through alias |
| :--- | :--- | :--- |
| Region `ts`, `dur` | Yes | No |
| Each source's own `ts`, `dur` | No | `<alias>.ts` |
| `PER` columns of the first source | Yes | Yes |
| `PER` columns of later sources | No | Yes |
| Every other source column | Yes, if only one source has it | Yes |

A bare name two sources share is ambiguous, and an error when something refers
to it.

`*`, `|> AS <alias>` and the result of a pipeline which ends at the
intersection all hold the columns found by bare name: the region's `ts` and
`dur`, then each source's columns in order. When two sources share a column
name, both copies are in the result, which then cannot be saved as a table. Add
a `|> SELECT` naming them through their aliases.

Interval rules:

- **Half-open:** `[0, 10)` and `[10, 20)` do not overlap.
- **Points:** A row with `dur = 0` is the instant `ts`. It overlaps `[a, b)`
  when `a <= ts < b`, and another point at the same instant. The region has
  `dur = 0`.
- **`NULL` bounds:** A row with a `NULL` `ts` or `dur` is skipped.
- **Negative bounds:** A negative `ts` or `dur` is an error, `ts or dur is
  below zero`. That includes the `dur = -1` of an unfinished slice or of
  `INTERVALS FROM EVENTS ... KEEPING LAST OPEN`: filter those out, or close
  them with `CLOSING LAST AT`, first.
- **Overflow:** `ts + dur` beyond the 64-bit range fails with `integer
  overflow`.
- **`NULL` in `PER` columns:** Rows holding `NULL` in a `PER` column agree on
  it, as in `GROUP BY`.

### `GRAPH ... TREE` {#graph-tree}

Reduces a graph to a tree over the nodes reachable from a set of seeds:

```railroad
Diagram(
  Terminal('GRAPH'), Choice(0, Terminal('BFS'), Terminal('DFS'),
    Terminal('DOMINATOR')),
  Terminal('TREE'),
  Terminal('NODES'), NonTerminal('source'),
  Terminal('EDGES'), NonTerminal('source'),
  Terminal('FROM'), NonTerminal('source'))
```

```sql
GRAPH DOMINATOR TREE
  NODES heap_graph_object
  EDGES (SELECT owner_id AS src, owned_id AS dst FROM heap_graph_reference)
  FROM (SELECT id FROM heap_graph_object WHERE root_type IS NOT NULL)
|> TREE ACCUMULATE UP SUM(self_size) AS retained_size
```

#### Requirements

- `NODES` has an `id` column, `EDGES` has `src` and `dst` columns, and `FROM`
  has an `id` column. All of them hold integers.
- No two nodes have the same `id`, and every node has one.

#### Output

One row for each node reachable from the seeds, with every `NODES` column and
`parent_id`, the `id` of the node's parent in the tree. `parent_id` is `NULL`
for a root. A `NODES` column named `parent_id` is not carried. Parents come
before their children. `NODES` can be given an alias, which qualifies its
columns.

| Kind | Roots | A node's parent |
| :--- | :--- | :--- |
| `BFS` | Every seed | The first node searched with an edge to it |
| `DFS` | Each seed not reached from an earlier one | The node it was reached from |
| `DOMINATOR` | Every seed | Its immediate dominator |

#### Graph rules

- **Order:** Seeds are searched, and each node's edges followed, in the order
  their rows arrive. Where a node can be reached from several equally good
  parents, that order picks one, so sort `FROM` or `EDGES` to choose.
- **Missing nodes:** An edge or seed whose `id` is not a node, or is `NULL`,
  is ignored. `NODES` can be a subset of the graph `EDGES` describes.
- **Dominators:** A node's dominators are the nodes every path to it from the
  seeds passes through, as though one more node had an edge to every seed.

---

## Aggregates

`INTERVAL FLATTEN`, `TREE ACCUMULATE` and `AGGREGATE` take an
`<aggregate-list>`, and treat every aggregate the same way:

```railroad aggregate-list
Diagram(OneOrMore(
  Sequence(NonTerminal('aggregate'), Terminal('AS'), NonTerminal('name')),
  Terminal(',')))
```

```railroad aggregate
Diagram(Choice(0,
  Sequence(Terminal('COUNT'), Terminal('('), Terminal('*'), Terminal(')')),
  Sequence(
    Choice(0, Terminal('COUNT'), Terminal('SUM'), Terminal('MIN'),
           Terminal('MAX')),
    Terminal('('), NonTerminal('column'), Terminal(')')),
  Sequence(
    Terminal('ARG_MAX'), Terminal('('), NonTerminal('arg'), Terminal(','),
    NonTerminal('value'), Terminal(')')),
  Sequence(
    Terminal('PERCENTILE_DISC'), Terminal('('), NonTerminal('column'),
    Terminal(','), NonTerminal('fraction'), Terminal(')'))))
```

- **Forms:** Each aggregate needs an `AS` name. Expressions, `DISTINCT`,
  `FILTER`, `OVER` and other functions are rejected.
- **`COUNT(*)`** counts rows, and **`COUNT(column)`** the rows where the column
  is not `NULL`.
- **`SUM`, `MIN` and `MAX`** skip `NULL`s and return `NULL` if every value is
  `NULL`.
- **`ARG_MAX(arg, value)`** gives `arg` on the row with the largest `value`,
  such as the name of the longest slice. Rows whose `value` is `NULL` are
  skipped, and it returns `NULL` if every `value` is. Of rows tied for the
  largest, the first to arrive wins in `AGGREGATE`; elsewhere which one wins is
  not defined. ClickHouse calls it `argMax`, DuckDB `arg_max`, and Trino, Spark
  and Snowflake `max_by`.
- **`PERCENTILE_DISC(column, fraction)`** gives the value that `fraction` of the
  way through the column's values in order, so 0.5 for the median and 0.99 for
  the 99th percentile. As in SQLite it rounds down to one of the values, and
  skips `NULL`s. `fraction` is a number from 0 to 1 written in the query. It
  keeps every value in memory. `OVER` with `ORDER BY` reads all the values so far
  again for each new row, so is slow for partitions of many thousands of rows.
- **Types:** `COUNT`, `MIN` and `MAX` take any column, and `SUM` and
  `PERCENTILE_DISC` a numeric one. `ARG_MAX` takes any `arg` and a numeric
  `value`. A column from a SQL source whose type is not known in advance is read
  as integers, checked when the query runs.
- **Results:** Counts are `LONG`. `SUM`, `MIN`, `MAX` and `PERCENTILE_DISC` give
  the type of their column, and `ARG_MAX` that of its `arg`. `MIN` and `MAX`
  compare strings by their bytes, and doubles with `-0.0` equal to `0.0`. An
  integer `SUM` which overflows is an error; a double `SUM` adds its values in
  the order they arrive.
- **Scope:** Every aggregate reads the row from before the stage, so one
  aggregate cannot read another.
- **Names:** An aggregate can take a name another column has. That name is then
  ambiguous, and an error when a later stage refers to it.

---

## Expressions {#expressions}

`SELECT`, `EXTEND` and `SET` can compute values from:

- Columns, `NULL`, and number and string literals.
- `+`, `-`, `*`, `/` and `%` on numbers. Any null operand gives null, and division
  or remainder by zero gives null, as in SQLite. An integer overflow fails the
  query where SQLite would answer with a double.

- `=`, `==`, `!=`, `<>`, `<`, `<=`, `>` and `>=`, which give 0 or 1, or null if
  either side is. Strings compare by their bytes. An integer is compared with a
  floating-point literal exactly, as in [`WHERE`](#where), and with any other
  floating-point value as a double. Comparing a string with a number is an
  error.

- `<expr> [NOT] GLOB <string>` and `<expr> [NOT] REGEXP <string>`, which give
  0 or 1, or null if `<expr>` is. The pattern must be a string literal, and
  `<expr>` a string. `REGEXP` matches part of a string unless the pattern is
  anchored, as SQL's `REGEXP` does, and a pattern which does not compile is an
  error.
- `<expr> IS [NOT] NULL`, which gives 0 or 1.
- `<expr> [NOT] IN (<literal>, ...)`, which gives 0 or 1, or null if `<expr>`
  is. With a `NULL` in the list it is null rather than 0 where `<expr>` is not
  listed. An integer is compared with a listed double exactly, so 2 matches
  `2.0` and never `2.5`.
- `<expr> [NOT] BETWEEN <expr> AND <expr>`, as `<expr> >= low AND <expr> <=
  high`.
- `AND`, `OR` and `NOT`, which give 0 or 1, or null where the answer is
  unknown, as in SQL: `NULL AND 0` is 0 and `NULL OR 1` is 1. Their operands
  are conditions, so must be numbers. `TRUE` and `FALSE` are 1 and 0.

- `CASE [<expr>] WHEN <expr> THEN <expr> ... [ELSE <expr>] END`, and
  `coalesce(<expr>, <expr>, ...)`, `ifnull(<expr>, <expr>)` and
  `iif(<condition>, <expr>, <expr>)`, which are `CASE`s. A `CASE` without
  `ELSE` gives `NULL` where no `WHEN` holds. Its values must be all numbers or
  all strings: an integer and a double give a double, and `NULL` goes with any
  type. A condition is true if it is a number other than zero. Every branch is
  computed for every row, so integer arithmetic in a branch can overflow and fail
  the query on a row which does not take it.
- `max(<expr>, <expr>, ...)` and `min(<expr>, <expr>, ...)`, the largest and
  smallest of two or more numbers on one row, or null if any of them is. If any
  is a floating-point value so is the result. Strings are not supported yet. With
  one argument they are aggregates, for [`AGGREGATE`](#aggregate) and
  [`OVER`](#window-functions).

Anything else, such as calling another function, is not supported yet.

### Window functions {#window-functions}

`SELECT` and `EXTEND` items can read values from other rows with `LEAD` and
`LAG`, and aggregate them with any function of [`AGGREGATE`](#aggregate):

```
LEAD|LAG(<expr> [, <offset> [, <default>]]) OVER (<window>)
<function>(<column>, ...) OVER (<window>)
COUNT(*) OVER (<window>)

<window>:
  [PARTITION BY <column>, ...] [ORDER BY <column> [ASC|DESC], ...]
```

- `LEAD` gives `<expr>` on the row `<offset>` rows after the current one in its
  partition, and `LAG` on the row `<offset>` rows before it. `<offset>` is an
  integer literal of 0 or more, 1 if left out.
- Where that row is outside the partition, the call gives `<default>`,
  computed on the current row, or `NULL` without one. `<default>` must have a
  type in common with `<expr>`, and both are converted to it.
- An aggregate without `ORDER BY` gives each row the result for its whole
  partition. With `ORDER BY` it gives a running result, of the rows up to and
  including the current one. Rows which tie on `ORDER BY` are added together, so
  they get the same result. This matches SQLite.
- A call is an expression like any other, so `ts - LAG(ts) OVER (...)` works.
- Without `PARTITION BY` all rows are one partition, and without `ORDER BY`
  rows keep the order they reach the stage in. Rows which tie on `ORDER BY`
  also keep that order, where SQLite leaves it undefined.
- The stage outputs rows grouped by partition, in the order each partition's
  first row arrived, and sorted by `ORDER BY` within each. A later
  [`ORDER BY`](#order-by) can change this.
- A `WHERE` after the stage filters its output: it never changes the rows the
  calls read.

Frames (`ROWS`, `RANGE`, `GROUPS`, `BETWEEN`, `EXCLUDE`), `FILTER`, named
windows, other window functions, `NULLS FIRST` and `NULLS LAST`, keys and
aggregate arguments other than columns, and offsets other than integer literals
are not supported yet.

---

## Stages

### `WHERE` {#where}

Keeps the rows for which a condition is true:

```railroad
Diagram(Terminal('WHERE'), NonTerminal('expr'))
```

- The condition is any [expression](#expressions) giving a number. A row is
  kept if it is neither null nor zero, as in SQL, so `NULL` matches nothing,
  and neither does `NOT NULL`.
- Conditions joined by `AND` that test a column against literals, such as
  `dur > 1000`, `name GLOB 'Graphics*'`, `name REGEXP '^a'`,
  `track_id IN (1, 2)`, `ts BETWEEN 0 AND 10` or `parent_id IS NULL`, are
  tested first, by searching the table's sorted columns and indexes where they
  can. The others, such as `a > 2 OR b > 2` or `ts + dur > end_ts`, are tested
  after. The order conditions are computed in is otherwise unspecified, so an
  overflow on a row another condition drops may still fail the query.
- A string is never converted to a number or a number to a string. Comparing a
  numeric column with a string, or a string column with a number, is an error:
  `dur = '5'` fails with `expected a number to compare with a numeric column,
  but got a string`. Plain SQL over a Perfetto table does not fail here: it
  matches nothing.
- Keeps all columns and aliases, and the order of the rows.

### `DISTINCT` {#distinct}

Removes repeated rows:

```railroad
Diagram(Terminal('DISTINCT'))
```

- Rows are equal when they agree on every column found by bare name. `NULL`s
  are equal.
- Columns only an alias finds, such as an intersection's `x.ts`, are not
  compared, and are dropped since they have no one value per row. Aliases are
  kept, holding only the columns that were compared.
- The first of each set of equal rows is kept, and kept rows stay in order.
- A row can have at most 64 columns.

### `ORDER BY` {#order-by}

Sorts the rows:

```railroad
Diagram(
  Terminal('ORDER'), Terminal('BY'),
  OneOrMore(
    Sequence(NonTerminal('column'),
      Optional(Choice(0, Terminal('ASC'), Terminal('DESC')))),
    Terminal(',')))
```

- The first key decides the order and each later key breaks ties. Each defaults
  to `ASC`.
- A key is a column, which can be qualified. Expressions are not supported yet.
- Strings sort by their bytes, as SQLite's default `BINARY` collation does.
- `NULL`s come first when ascending and last when descending, as in SQLite.
- Rows equal on every key keep their order.
- Keeps all columns and aliases.
- `JOIN`, the interval stages, `TREE ACCUMULATE`, `GRAPH TREE` and
  `AGGREGATE` arrange rows their own way, so put `ORDER BY` after them.

### `LIMIT` {#limit}

Keeps the first rows, after skipping some:

```railroad
Diagram(
  Terminal('LIMIT'), NonTerminal('count'),
  Optional(Sequence(Terminal('OFFSET'), NonTerminal('skipped'))))
```

- Skips `<skipped>` rows, then keeps up to `<count>` rows, in the order they
  arrive. Put it after [`ORDER BY`](#order-by) to keep the first rows of a
  sort.
- `<count>` and `<skipped>` are integer literals. As in SQL, a negative count
  keeps every row and a negative offset skips none.
- Keeps all columns and aliases.

### `LIMIT ... PER` {#limit-per}

Keeps the first rows of each group, after skipping some of each:

```railroad
Diagram(
  Terminal('LIMIT'), NonTerminal('count'),
  Optional(Sequence(Terminal('OFFSET'), NonTerminal('skipped'))),
  Terminal('PER'), OneOrMore(NonTerminal('column'), Terminal(',')))
```

- A group is the rows equal in every `PER` column. `NULL`s are equal to each
  other, as in [`DISTINCT`](#distinct).
- For each group, skips its first `<skipped>` rows, then keeps up to
  `<count>` of them, in the order they arrive. Put it after
  [`ORDER BY`](#order-by) to keep the first rows of each group by a sort.
- `<count>` and `<skipped>` are as in [`LIMIT`](#limit).
- Keeps all columns and aliases, and the rows kept stay in their order.

For example, the three longest slices on each track:

```sql
FROM slice
|> ORDER BY dur DESC
|> LIMIT 3 PER track_id;
```

In SQL this needs a window function, such as keeping the rows whose
`row_number() OVER (PARTITION BY track_id ORDER BY dur DESC)` is at most 3.
ClickHouse spells it `LIMIT 3 BY track_id`.

### `JOIN` {#join}

Adds to each row the columns of each row of another relation whose key
matches:

```railroad
Diagram(
  Optional(Choice(0, Terminal('INNER'), Terminal('LEFT'))), Terminal('JOIN'),
  NonTerminal('source'),
  Choice(0,
    Sequence(Terminal('ON'),
             OneOrMore(Sequence(NonTerminal('column'), Terminal('='),
                                NonTerminal('column')),
                       Terminal('AND'))),
    Sequence(Terminal('USING'), Terminal('('),
             OneOrMore(NonTerminal('column'), Terminal(',')),
             Terminal(')'))))
```

- Each equality of `ON` names one column of each side, which must be equal.
  `USING` names columns both sides have, and keeps only the input's. A row
  matches when every pair of columns is equal.
- Keys can be integers, doubles or strings. An integer matches a double of
  the same value. A string never matches a number: that is an error.
- A null in any key column matches nothing, on either side.
- A row is output once for each right side row with its key.
- An inner join holds in memory the side expected to be cheaper to hold
  after its `WHERE`s, and streams the other past it. A left join holds its
  right side. A `LEFT JOIN` whose unmatched rows a later `WHERE` or `JOIN`
  drops anyway runs as an inner join. Consecutive joins of three or more
  tables are joined in the order expected to make the fewest rows, whatever
  the order written.
- An inner join drops rows without a match, and a left join keeps them once,
  with nulls for the right side's columns.
- Outputs the input's columns, then the right side's. The rows have no known
  order. The right side's alias, if it has one, qualifies its columns.

### `INTERVAL FLATTEN` {#interval-flatten}

Splits overlapping intervals into segments and aggregates the rows active in
each:

```railroad
Diagram(
  Terminal('INTERVAL'), Terminal('FLATTEN'), Optional(NonTerminal('per-clause')),
  Terminal('AGGREGATE'), NonTerminal('aggregate-list'))
```

- **Intervals:** Bare `ts` and `dur`, which must be integer columns. Input does
  not need to be sorted.
- **Groups:** Each combination of `PER` values is flattened on its own. Without
  `PER`, all rows are one group. `NULL` keys group together.
- **Aggregates:** At least one; see [Aggregates](#aggregates). Each is taken
  over the rows covering a segment.
- **Output:** `ts`, `dur`, the `PER` columns, then the aggregates. Every other
  column and all aliases are dropped. A `PER` column listed twice is output
  once.

Interval rules:

- **Segments:** Output splits at every input start and end. Gaps with no rows
  give no output. Neighbouring segments are not merged even when their values
  match.
- **Points:** Rows with `dur = 0` at one instant give one extra segment with
  `dur = 0`. Its aggregates cover those points and the intervals active at that
  instant: intervals starting there count, intervals ending there do not.
  Points do not count towards other segments.
- **`NULL` bounds:** Rows with a `NULL` `ts` or `dur` are skipped.
- **Negative bounds:** A negative `ts` or `dur` is an error, `ts or dur is
  below zero`. That includes the `dur = -1` of an unfinished slice or of
  `INTERVALS FROM EVENTS ... KEEPING LAST OPEN`: filter those out, or close
  them with `CLOSING LAST AT`, first.
- **Overflow:** `ts + dur` beyond the 64-bit range fails with `integer
  overflow`.

For an example, see
[Flattening Overlapping Intervals](/docs/analysis/perfetto-sql-pipe-getting-started.md#flattening-overlapping-intervals-interval-flatten).

### `INTERVAL RESAMPLE` {#interval-resample}

Sum weighted durations in fixed periods aligned to timestamp zero.

```railroad
Diagram(
  Terminal('INTERVAL'), Terminal('RESAMPLE'), NonTerminal('expr'),
  Terminal('WEIGHT'), Terminal('BY'), NonTerminal('column'),
  Terminal('AS'), NonTerminal('name'))
```

The period must be a positive constant integer. For each period that contains
part of an interval, the stage multiplies the duration of that part by the
row's integer weight and sums the products. It returns the period start as
`ts` and the sum under the name given by `AS`, in timestamp order. A zero
sum still produces a row. Empty periods produce no rows.

Input rows must have integer `ts` and `dur` columns. The planner sorts them
by `ts` if needed. The stage skips rows with a missing bound or zero duration.
Negative bounds, overlapping intervals, null weights and signed 64-bit
arithmetic overflow are errors.

For overlapping inputs, use [`INTERVAL FLATTEN`](#interval-flatten) first.
This example counts concurrent intervals and sums their time in periods of
10 nanoseconds. The two totals are 5 and 15 nanoseconds.

```sql
FROM (SELECT 5 AS ts, 15 AS dur UNION ALL SELECT 10, 5)
|> INTERVAL FLATTEN AGGREGATE COUNT(*) AS active
|> INTERVAL RESAMPLE 10 WEIGHT BY active AS runtime;
```

### `INTERVAL FILL GAPS` {#interval-fill-gaps}

Keeps every row and adds a row for each stretch of a background interval which
no row covers:

```railroad
Diagram(
  Terminal('INTERVAL'), Terminal('FILL'), Terminal('GAPS'), Terminal('WITH'),
  NonTerminal('source'), Optional(NonTerminal('per-clause')))
```

`<source>` holds the background intervals.

- **Intervals:** Bare `ts` and `dur`, in the input and the background.
- **Lanes:** Each combination of `PER` values is filled on its own. The
  background has either every `PER` column or none of them:
  - With them, it says which lanes exist. A lane with no input is filled whole,
    and input in a lane the background does not have gets no fillers.
  - Without them, the same background applies to every lane in the input.
- **Fillers** take each background column's value by name, their lane's `PER`
  values, and `NULL` for every other column. Every background column must also
  be in the input.
- **Types:** A column takes one type across both inputs. A column holding
  strings in one and numbers in the other is an error.
- **Output:** The input's columns. Rows come out in no particular order. Aliases
  are kept.

Interval rules:

- **Coverage:** Overlapping input rows cover their union. A point does not
  split a filler.
- **`NULL` bounds:** An input row with a `NULL` `ts` or `dur` covers nothing,
  but is still output.
- **Negative bounds:** A negative `ts` or `dur` is an error, `ts or dur is
  below zero`. That includes the `dur = -1` of an unfinished slice or of
  `INTERVALS FROM EVENTS ... KEEPING LAST OPEN`: filter those out, or close
  them with `CLOSING LAST AT`, first.
- **Overflow:** `ts + dur` beyond the 64-bit range fails with `integer
  overflow`.
- **Overlapping background:** Background rows which overlap within a lane are
  an error.

For an example, see
[Filling Gaps](/docs/analysis/perfetto-sql-pipe-getting-started.md#filling-gaps-interval-fill-gaps).

### `INTERVAL KEY OVERLAPPING` {#interval-key-overlapping}

Gives each row a key for the unbroken span of time it is part of:

```railroad
Diagram(
  Terminal('INTERVAL'), Terminal('KEY'), Terminal('OVERLAPPING'),
  Optional(NonTerminal('per-clause')), Terminal('AS'), NonTerminal('key'))
```

- **Intervals:** Bare `ts` and `dur`, which must be integer columns. Input does
  not need to be sorted.
- **Keys:** Two rows get the same key when they overlap or touch, directly or
  through other rows. A gap of any size starts a new key.
- **Lanes:** Rows with different `PER` values never share a key. Without `PER`,
  all rows are one lane. `NULL` values are equal to each other.
- **Values:** Keys are integers counting from 0. Their values are not stable
  across queries, so only use them to compare rows of one stage's output.
- **Output:** Every input column, then the key. Aliases are kept but do not
  include the new column.

Interval rules:

- A row with a `NULL` `ts` or `dur` gets a `NULL` key.
- **Negative bounds** are an error. Filter out unfinished slices, which have
  `dur = -1`, first.
- **Overflow** is an error.
- Errors are only checked if a later stage reads the key; otherwise the stage is
  skipped.

To get one row per span, use
[`INTERVAL MERGE OVERLAPPING`](#interval-merge-overlapping).

### `INTERVAL MERGE OVERLAPPING` {#interval-merge-overlapping}

Merges the rows of each unbroken span of time into one:

```railroad
Diagram(
  Terminal('INTERVAL'), Terminal('MERGE'), Terminal('OVERLAPPING'),
  Optional(NonTerminal('per-clause')),
  Terminal('AGGREGATE'), NonTerminal('aggregate-list'))
```

- **Merging:** Rows are merged when
  [`INTERVAL KEY OVERLAPPING`](#interval-key-overlapping) would give them the
  same key.
- **Aggregates:** At least one; see [Aggregates](#aggregates). They combine the
  rows of each span.
- **Output:** `ts` and `dur` covering the span, the `PER` columns, then the
  aggregates. Every other column and all aliases are dropped.
- Rows with a `NULL` `ts` or `dur` are skipped.
- **Errors:** The same as `INTERVAL KEY OVERLAPPING`.

The `PER` columns decide what is merged. With `PER utid`, this gives the times
each thread has any state. Adding `state` gives the runs of each state:

```
FROM thread_state
|> WHERE dur >= 0
|> INTERVAL MERGE OVERLAPPING PER utid, state AGGREGATE COUNT(*) AS fragments;
```

A gap always ends a span. To merge across gaps, fill them first with
[`INTERVAL FILL GAPS`](#interval-fill-gaps).

### `INTERVALS FROM EVENTS` {#intervals-from-events}

Turns each event into the interval until the next event in its lane:

```railroad
Diagram(
  Terminal('INTERVALS'), Terminal('FROM'), Terminal('EVENTS'),
  Optional(NonTerminal('per-clause')),
  Choice(0,
    Sequence(Terminal('KEEPING'), Terminal('LAST'), Terminal('OPEN')),
    Sequence(Terminal('CLOSING'), Terminal('LAST'), Terminal('AT'),
             Terminal('('), NonTerminal('expr'), Terminal(')'))))
```

```sql
FROM counter
|> INTERVALS FROM EVENTS PER track_id KEEPING LAST OPEN
```

- **Events:** A bare `ts`, which must be an integer column. Input does not need
  to be sorted.
- **Lanes:** Each combination of `PER` values is a lane of its own. Without
  `PER`, all rows are one lane. `NULL` keys group together.
- **Last event:** `KEEPING LAST OPEN` gives the last event of each lane
  `dur = -1`, an interval which never ends. Other interval stages refuse it,
  so close it with `CLOSING LAST AT` before one. `CLOSING LAST AT (<expr>)`
  ends it at `<expr>`, a constant [expression](#expressions) which is the same
  for every lane. It cannot read columns, or call functions such as
  `trace_end()` yet.
- **Output:** Every input row, with `dur` replacing the input's `dur` if it has
  one, or else right after `ts`. More than one bare `dur` in the input is an
  error. Aliases keep the input's `dur`.

Interval rules:

- **Durations:** An event's `dur` is the next event's `ts` in its lane minus
  its own. Events at the same `ts` are not merged: all but the last of them
  get `dur = 0`. Which of them comes last is not specified. Equal values in
  consecutive events are not merged either: each event is its own interval.
- **Last event:** A close before the last event's `ts` gives `dur = 0`. A
  `NULL` close gives `dur = -1`, which other interval stages refuse.
- **`NULL` bounds:** A row with a `NULL` `ts` is not an event, but is still
  output, with a `NULL` `dur`.
- **Negative bounds:** A negative `ts` is an error, `ts or dur is below zero`.
- **`STOP`** events, which the grammar accepts, are not supported yet.

### `TREE ACCUMULATE` {#tree-accumulate}

Aggregates up or down a tree:

```railroad
Diagram(
  Terminal('TREE'), Terminal('ACCUMULATE'),
  Choice(0, Terminal('UP'), Terminal('DOWN')),
  NonTerminal('aggregate-list'))
```

- **Tree:** Bare `id` and `parent_id`. Roots have `parent_id IS NULL`.
- **Directions:**
  - `UP`: each node's aggregate covers itself and all its descendants. Rows
    come out children first.
  - `DOWN`: each node's aggregate covers itself and all its ancestors. Rows
    come out parents first.
- **Aggregates:** See [Aggregates](#aggregates). `COUNT(*)` going `DOWN` is a
  node's depth, counting from 1.
- **Output:** Every input column, then the aggregates. Aliases are kept but do
  not include the new columns.
- **Errors:** Two rows with one `id`, a row which is its own parent, and a
  `parent_id` with no row of that `id`. These are only checked if a later stage
  reads one of the aggregates; otherwise the stage is skipped.

### `TREE KEY PATHS` {#tree-key-paths}

Gives each node a key for its root-to-node path of some columns:

```railroad
Diagram(
  Terminal('TREE'), Terminal('KEY'), Terminal('PATHS'), Terminal('BY'),
  OneOrMore(NonTerminal('column'), Terminal(',')),
  Terminal('AS'), Terminal('('), NonTerminal('key'), Terminal(','),
  NonTerminal('parent-key'), Terminal(')'))
```

- **Tree:** Bare `id` and `parent_id`. Roots have `parent_id IS NULL`.
- **Keys:** Two nodes get the same key when their parents have the same key and
  they agree on the columns. Roots are keyed by the columns alone. `NULL`s are
  equal to each other.
- **Values:** Keys are integers counting from 0, in the order paths are first
  seen. Their values are not stable across queries, so only use them to compare
  rows of one stage's output.
- **Output:** Every input column, then the key and the parent's key, which is
  `NULL` for a root. Rows come out parents first. Aliases are kept but do not
  include the new columns.
- **Errors:** The same as `TREE ACCUMULATE`, also only checked if a later stage
  reads a key. A column changing type between rows.
- `ORDER BY` after the columns, which keys only adjacent nodes together, is not
  supported yet.

To build a tree with one node per distinct path, use
[`TREE MERGE PATHS`](#tree-merge-paths).

### `TREE MERGE PATHS` {#tree-merge-paths}

Merges the nodes with the same root-to-node path of some columns into one:

```railroad
Diagram(
  Terminal('TREE'), Terminal('MERGE'), Terminal('PATHS'), Terminal('BY'),
  OneOrMore(NonTerminal('column'), Terminal(',')),
  Terminal('AGGREGATE'), NonTerminal('aggregate-list'))
```

- **Tree:** Bare `id` and `parent_id`. Roots have `parent_id IS NULL`.
- **Merging:** Nodes are merged when [`TREE KEY PATHS`](#tree-key-paths)
  would give them the same key. Sibling nodes which agree on the columns merge,
  and so do their children, giving one node per distinct path. Roots which
  agree on the columns merge too.
- **Aggregates:** At least one; see [Aggregates](#aggregates). They combine the
  rows of each merged node.
- **Output:** `id` and `parent_id` for the merged tree, the columns, then the
  aggregates. Every other column and all aliases are dropped. The ids are not
  stable across queries.
- **Errors:** The same as `TREE KEY PATHS`.
- `ORDER BY` after the columns is not supported yet, as in `TREE KEY PATHS`.

For example, a flamegraph of callstacks:

```
FROM callstacks
|> TREE MERGE PATHS BY name AGGREGATE SUM(self_weight) AS self_weight
|> TREE ACCUMULATE UP SUM(self_weight) AS total_weight;
```

### `AGGREGATE` {#aggregate}

Collapses each group of rows into one:

```railroad
Diagram(
  Terminal('AGGREGATE'), NonTerminal('aggregate-list'),
  Optional(NonTerminal('group-by')))
```

```railroad group-by
Diagram(
  Terminal('GROUP'), Terminal('BY'),
  OneOrMore(
    Sequence(NonTerminal('column'),
      Optional(Sequence(Terminal('AS'), NonTerminal('name')))),
    Terminal(',')))
```

- **Groups:** Rows that agree on every `GROUP BY` column. A key can have any
  type and can be qualified. `NULL` keys group together. Without `GROUP BY`,
  all rows are one group, which gives a row even when there are no rows.
- **Aggregates:** At least one; see [Aggregates](#aggregates).
- **Output:** The keys, then the aggregates. A key is named by its `AS` name,
  or else its column name without qualifier. Every other column and all aliases
  are dropped. A key listed twice, even as `cpu` and `t.cpu`, groups once
  and is output once, under the first name it is listed with.
- **Order:** Groups come out in the order their first rows arrived.

For example, CPU time per slice:

```sql
INCLUDE PERFETTO MODULE slices.with_context;

INTERVAL INTERSECTION OF (
  (SELECT id, ts, dur, utid FROM thread_slice WHERE dur > 0) AS s,
  (SELECT ts, dur, utid FROM sched WHERE dur > 0) AS running
) PER utid
|> AGGREGATE SUM(dur) AS cpu_time GROUP BY s.id
|> ORDER BY id;
```

### `SELECT` {#select}

Replaces the row with the listed items, and clears all aliases:

```railroad
Diagram(Terminal('SELECT'), OneOrMore(NonTerminal('item'), Terminal(',')))
```

Each `<item>` is one of:

```railroad item
Diagram(Choice(0,
  Sequence(NonTerminal('column'),
    Optional(Sequence(Terminal('AS'), NonTerminal('name')))),
  NonTerminal('star')))
```

- **A column.** Without `AS`, it keeps its name.
- **An expression** (see [Expressions](#expressions)) with `AS` and a name.
- **A `<star>`:**

```railroad star
Diagram(
  Optional(Sequence(NonTerminal('alias'), Terminal('.'))), Terminal('*'),
  Optional(NonTerminal('except')), Optional(NonTerminal('replace')))
```

```railroad except
Diagram(
  Terminal('EXCEPT'), Terminal('('),
  OneOrMore(NonTerminal('name'), Terminal(',')), Terminal(')'))
```

```railroad replace
Diagram(
  Terminal('REPLACE'), Terminal('('),
  OneOrMore(
    Sequence(NonTerminal('column'), Terminal('AS'), NonTerminal('target')),
    Terminal(',')),
  Terminal(')'))
```

A star works as follows:

1. `*` is the columns found by bare name. After `INTERVAL INTERSECTION OF`,
   that leaves out each source's own `ts` and `dur`. `<alias>.*` is the
   columns the alias had when it was set.
2. `EXCEPT` removes every column with a listed name. Each name must match at
   least one column and be listed once, and at least one column must remain.
3. `REPLACE (<column> AS <target>)` puts `<column>`'s values in `<target>`,
   keeping `<target>`'s name and position. `<column>` is looked up in the row
   before the stage; `<target>` must be one column left after `EXCEPT`.
4. Every column a star adds can be referred to by bare name in later stages.

### `EXTEND` {#extend}

Adds columns at the end of the row, keeping every column and alias:

```railroad
Diagram(Terminal('EXTEND'), OneOrMore(NonTerminal('item'), Terminal(',')))
```

- Items are as in `SELECT`, except that a bare `*` is not allowed. Use
  `<alias>.*` to add an alias's columns.
- Items read the row before the stage, so one cannot refer to another.
- Aliases do not include the new columns.

### `DROP` {#drop}

Removes columns by name:

```railroad
Diagram(Terminal('DROP'), OneOrMore(NonTerminal('name'), Terminal(',')))
```

- Each name must match a column found by bare name, and removes every column
  of that name.
- Each name is listed once, and at least one column must remain.
- Aliases keep the dropped columns. An alias with the same name as a dropped
  column is removed.

### `RENAME` {#rename}

Renames columns in place:

```railroad
Diagram(
  Terminal('RENAME'),
  OneOrMore(
    Sequence(NonTerminal('old'), Terminal('AS'), NonTerminal('new')),
    Terminal(',')))
```

- Each `<old>` must be one column found by bare name, listed once.
- All renames happen together, so `|> RENAME x AS y, y AS x` swaps `x` and
  `y`.
- Renaming to an existing name is allowed; the name is then ambiguous.
- Aliases keep the old name.

### `SET` {#set}

Replaces the values of columns in place:

```railroad
Diagram(
  Terminal('SET'),
  OneOrMore(
    Sequence(NonTerminal('target'), Terminal('='), NonTerminal('column')),
    Terminal(',')))
```

- Each `<target>` must be one column found by bare name, listed once.
- Each `<column>` is looked up in the row before the stage. So `|> SET x = y, y = x` swaps the values of `x` and `y`. It can
  also be an [expression](#expressions).
- Aliases keep the old values. An alias with the same name as a target is
  removed.

### `AS` {#as}

Replaces all aliases with one alias for the current row:

```railroad
Diagram(Terminal('AS'), NonTerminal('alias'))
```

After `|> AS u`, earlier aliases are gone, and `u.<col>` and `u.*` are the
columns found by bare name at this point. After `INTERVAL INTERSECTION OF`,
`u.ts` is the region's `ts`, and the sources' own `ts` and `dur` can no longer
be reached.

---

## Names

- **Case:** Column names and aliases match regardless of ASCII case. Output
  keeps the case they were defined with.
- **Duplicates:** A stage can leave two columns with one name, as
  `|> RENAME x AS y` does when `y` exists. This is only an error when a later
  stage refers to that name without a qualifier. `DROP y` or `* EXCEPT (y)`
  removes every copy.
- **Quoting:** Names can be quoted with `"..."`, `` `...` `` or `[...]`. Inside
  `"..."` and `` `...` ``, a doubled quote is a literal quote.
