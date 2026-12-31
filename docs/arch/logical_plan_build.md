# Logical plan build

SQL AST → a typed logical operator tree whose expressions reference columns by
name. The builder binds SQL names while it builds: FROM items, subqueries and
each SELECT are built bottom-up, so every expression binds against the typed
outputs of its inputs. It never extracts join keys, pushes predicates, or
reorders joins — those are optimizer passes that run afterwards (see
[join_reorder.md](join_reorder.md), [predicate_pushdown.md](predicate_pushdown.md),
[decorrelation.md](decorrelation.md)).

## Pipeline position

```
parse → BuildPlan → source aliases / column qualification / typing
      → predicate pushdown → estimates → join ordering → equi-key extraction
      → semi/limit/top-sort rewrites → pruning → CTE optimization
      → physical lowering
```

`BuildPlan` binds and types the plan: every operator is typed as it is
created, and every SQL reference is rewritten to a physical column name. The
source-alias and qualification passes that follow leave such a plan unchanged
and serve plans written by hand; typing re-annotates it after rewrites change
its structure.

## Operators produced

| Operator | Carries |
|---|---|
| `source` | table, alias |
| `one-row` | nothing: one row of no columns |
| `filter` | one predicate expression |
| `project` | list of `(name, expression)` |
| `aggregate` | group keys (names), aggregate specs `(name, func, arg-expr\|null)` |
| `join` | left, right, keys `(leftCol,rightCol)`, type, residual expr (null) |
| `window` | partition keys (names), order keys, frame, function specs `(name, func, arg-expr\|null)` |

Join types: `Inner, Left, Right, Full, LeftSemi, RightSemi, LeftAnti, RightAnti`.

## Per-clause mapping

### FROM → left-deep cross-join chain

Comma-separated tables become a left-deep tree of `inner` joins with **empty
keys and no residual** (a pure cross product at build time):

```
FROM a, b, c
=>
join inner            (empty keys)
├─ join inner         (empty keys)
│  ├─ source a
│  └─ source b
└─ source c
```

A SELECT without FROM reads `one-row`, so WHERE, aggregation and the select
list apply to it as to any input: `SELECT 1 WHERE false` returns no row and
`SELECT count(*)` returns 1. It lowers to a task that emits that row, with no
table to resolve where the graph runs.

`a JOIN b ON <cond>` → one `join` whose whole `ON` is the **residual** (key
extraction happens later). `USING (c)` → a key on the `c` column of each side,
and the join exposes `c` once, as SQL requires: a bare `c` and `*` see the left
column of an inner or left join, while for a right or full join a projection
above the join computes `c` from the right column or as `COALESCE(a.c, b.c)`.
`a.c` and `b.c` still name each side.

### WHERE → conjuncts, decorrelation, filter

`WHERE` is split into top-level `&&` conjuncts. Each conjunct is dispatched:

- `EXISTS / IN` (and negations) → wrap the current node in a semi/anti join
  (see [decorrelation.md](decorrelation.md)).
- a conjunct containing a scalar subquery → `ExtractScalarSubqueries` rewrites it
  and attaches the subquery (cross join or decorrelating LEFT join).
- everything else → collected into a residual list.

The residual list becomes a single `filter` on top of the (possibly
join-wrapped) node:

```
WHERE a.x = b.y AND a.z > 5
=>
filter (&& (== a.x b.y) (> a.z 5))
└─ <FROM tree>
```

### SELECT / GROUP BY / HAVING → project / aggregate

Non-aggregated query → a single `project`.

Aggregated query (`GROUP BY` present, or any aggregate call in SELECT/HAVING):

```
project   (final SELECT list; drops helper columns)
└─ filter (HAVING, if present)
   └─ aggregate keys=[<group keys>] aggs=[<specs>]
      └─ project (only when arguments must be materialized — see below)
         └─ <WHERE tree>
```

`avg(x)` has no kernel; it is rewritten to `sum(x) / cast(count(x) as f64)`.
Aggregates with the same function over the same argument are one spec, so next
to `sum(x)` and `count(x)` an `avg(x)` adds only a projection expression.
`count(x)` over a column that cannot be NULL is `count(*)`.

### Aggregate argument materialization

The aggregate executor requires every aggregate **argument to be a column
reference**. When any argument is a computed expression, an inner `project`
materializes it (and passes the group keys through), and the spec's argument is
replaced by a reference:

```
sum(l_extendedprice * (1 - l_discount))  GROUP BY l_returnflag
=>
aggregate keys=[l_returnflag] aggs=[sum_0=sum(arg_0)]
└─ project (l_returnflag, arg_0 = (* l_extendedprice (- 1 l_discount)))
   └─ ...
```

Plain-column arguments (`sum(l_quantity)`) are passed through unchanged; the
inner project is then omitted unless a global key is needed (below). Equal
computed arguments share one column, so `avg(strlen(url))`, which becomes a
`sum` and a `count` of the same expression, evaluates `strlen` once per row.

### Functionally dependent group-key narrowing

For a plain `GROUP BY`, the builder removes key components that cannot split a
group already defined by another retained component:

```sql
SELECT 1, url, count(*) FROM hits GROUP BY 1, url
-- position 1 names the literal 1; physical group key: url

GROUP BY client_ip, client_ip - 1, client_ip - 2
-- physical group key: client_ip
```

The current conservative rule recognizes literal keys and integer affine
expressions (`x + c`, `x - c`, `c - x`, and `x * c`) when the base column `x`
is itself a group key. A literal is removed only when another key remains, so a
grouped empty input is not accidentally changed into a global aggregate. The
removed expressions stay in SELECT/HAVING and are evaluated from the retained
key once per output group.

This rewrite intentionally runs in the builder, after GROUP BY aliases
are resolved and before computed keys become materialized `gb_n` columns. A
later plan pass would otherwise see only the synthetic column reference and
would have to reconstruct its dependency through the lower project. GROUP BY
positions are resolved first, so a number that reaches this rewrite is a
constant.

`GROUPING SETS`, `ROLLUP`, and `CUBE` are excluded because their key subsets and
`GROUPING()` bit positions are observable.

### Name binding and output labels

A built relation carries, next to its typed plan, the SQL label of each output
column: `alias.col` for a FROM item, the output name for a SELECT. Labels are
what SQL references see. A reference matches a label by its qualified name or
by its bare column part; an ambiguous name, or a name that is no label, is an
error. Inside a subquery, names of its own FROM shadow those of the enclosing
query. Physical names only need to be unique where relations meet: a join
renames colliding columns of its right input, a SELECT with repeated labels
gives its outputs internal names, and the query's final projection restores the
public labels. Unaliased sources are named after their table and numbered when
one CTE definition or the main query reads the table again (`date_dim`,
`date_dim_1`).

Columns that the engine adds under fixed names, wherever it adds them, have
internal names: a subquery's outputs, the bounds of a HOP window, the join keys
that passes compute, the grouping-set id, the Parquet row locator. So do the
temporaries that kernel expansion puts beside input columns (a nullable operand,
a shared operand). An internal name starts with the control character U+0001.
The lexer refuses it in quoted identifiers, and the builder refuses a table
whose column name holds it, so no SQL name or table column equals an internal
name. EXPLAIN shows the character as `$` (`$scalar_0`). Generated names that
skip every name of their SELECT, such as aggregate slots (`count_0`) and sort
helpers, need no marker.

Grouping expressions and aggregate calls bind against the aggregate input, and
the SELECT output is typed before DISTINCT and ORDER BY. Stars expand over the
FROM relation; helper columns added for subqueries do not become visible
outputs. An ORDER BY name matches an output label, and output columns that share
the label must be the same expression. An ORDER BY expression bound like the
SELECT list refers to a selected expression, even when aggregation has changed
how that expression is computed; any other expression becomes a hidden column
of the top projection, over the distinct rows under SELECT DISTINCT. A name in
such an expression that is no input column of that projection stands for the
expression of the explicitly named output it refers to. Derived-table
aliases and CTE column lists rename typed outputs, in place when a projection is
on top.

A bare integer in GROUP BY or ORDER BY is the position of a SELECT output,
counted after star expansion and struct flattening; other constants, such as
`TRUE` or `1 + 0`, stay constants. An ORDER BY position names the output column
itself, so repeated labels stay apart. A GROUP BY position, like an alias, makes
the item's bound expression the key, and keys that bind to one input column are
one key. GROUP BY resolves its positions before the aggregate that the items read
exists, so it types them over the input columns and the aggregate results. An
item that reads a window, subquery or `GROUPING()` result is typed only above the
aggregate and counts as one column, so a struct-return item of that kind before a
GROUP BY position needs `AS (...)`. Hidden sort columns and the correlation
outputs that decorrelation adds to a subquery's SELECT list are not positions.

### NULL order in sort keys

NULL sorts as larger than every value, as in PostgreSQL: an ORDER BY key without
a modifier is `NULLS LAST` when ascending and `NULLS FIRST` when descending, and
an explicit `NULLS FIRST` or `NULLS LAST` overrides that. The builder records
what the query said (`nulls-default`, `nulls-first`, `nulls-last` in the plan)
and `EffectiveSortNulls` resolves the default from the direction, so every
consumer of a sort key applies one rule: the sort operator, the top-N under
`LIMIT` and `OFFSET`, the merge of sorted partitions, the window `PARTITION BY` /
`ORDER BY` sort and peer detection, and the browser runtime. The default decides
which rows `LIMIT` keeps. DuckDB differs: it puts NULLs last in both directions,
so a comparison with DuckDB spells out `NULLS FIRST` for a descending key.

### Affine integer aggregates

Before argument materialization, aggregates over one integer column and integer
literals are normalized using the affine form `a * x + b`:

```
sum(a * x + b)  =>  a * sum(x) + b * count(x)
avg(a * x + b)  =>  (a * sum(x) + b * count(x)) / count(x)
count(a * x + b) => count(x)
min(a * x + b)  =>  a * min(x) + b
max(a * x + b)  =>  a * max(x) + b
```

For a negative `a`, `min` and `max` exchange places. The collector deduplicates
the resulting base slots, so a wide select list such as `sum(x + 10),
sum(x + 11), avg(x + 123), avg(x + 1234)` uses only `sum(x)` and `count(x)`
reducers. (`avg` already has no native reducer in qdb.) For a nullable `x`,
`count(x)`, not `count(*)`, preserves SQL NULL semantics; an all-NULL group
remains NULL because the derived value still depends on the nullable base
aggregate. The rewrite is intentionally limited to integer columns.
Floating-point aggregates keep their original row-wise expressions because
changing the evaluation or accumulation order can change rounding.

The rewrite is disabled when a `GROUPING SETS`, `ROLLUP`, or `CUBE` expansion
produces multiple sets. Those kernels mask omitted grouping-key columns; a
computed argument such as `sum(k + 1)` must remain a separate materialized
column so subtotal sets still aggregate the original `k` values.

### count(distinct col) → double aggregation

There is no distinct kernel. `count(distinct x)` grouped by `G` is realized as a
dedup aggregate (no measures) under a counting aggregate:

```
SELECT p_brand, count(distinct ps_suppkey) GROUP BY p_brand
=>
aggregate keys=[p_brand] aggs=[count_0=count(ps_suppkey)]
└─ aggregate keys=[p_brand, ps_suppkey]            -- dedup, no measures
   └─ ...
```

Only `count(distinct <single column>)` is supported; distinct over several
columns is rejected. A distinct count may be mixed with plain `sum`, `count`,
`min` and `max` over columns: the inner aggregate computes the plain ones per
(group keys, distinct column) and the outer one merges them, so the input is
still scanned once.

### SELECT DISTINCT

An `aggregate` with all output columns as group keys and no measures.

### Window functions → window

A window call (`f(...) OVER (PARTITION BY ... ORDER BY ... <frame>)`) is evaluated
**after** WHERE / GROUP BY / HAVING and **before** the final SELECT projection.
Functions that share one identical spec (partition + order + frame) are grouped
into a single `window` node; distinct specs stack into several:

```
project   (final SELECT list; window calls replaced by references)
└─ window  partition=[...] order=[...] fns=[w_0=rank, ...]      -- one per spec
   └─ filter (HAVING, if present)
      └─ aggregate / <WHERE tree>
```

- The node **preserves every input row and column** and appends one output
  column (`w_<n>`) per function; the SELECT expression referencing the window is
  rewritten to that column.
- Aggregates inside a window argument or its PARTITION/ORDER (`sum(sum(x)) OVER`,
  `rank() OVER (ORDER BY sum(x))`) are hoisted into the aggregate below, so by the
  time the window is built its keys/arguments are over the aggregated relation.
- Computed partition/order keys and function arguments are materialized into a
  pass-through `project` below the window (like aggregate argument
  materialization); plain columns are used directly.
- The **default frame** is materialized by the parser: `RANGE UNBOUNDED PRECEDING
  AND CURRENT ROW` when ORDER BY is present, else `... AND UNBOUNDED FOLLOWING`
  (the whole partition).

Supported functions (qdb v1): `rank`, `sum`, `avg`, `max`.

## CTE (WITH)

A CTE is built once as a canonical definition. Each reference points to that
definition, so reuse remains an optimizer choice instead of being erased by
unconditional build-time inlining. The optional column-alias list renames the
definition's output.

```text
WITH r (k, v) AS (SELECT a, sum(b) FROM t GROUP BY a)
SELECT ... FROM r, r AS other
=> one definition of r, two references
=> optimizer: inline copies or materialize r once for both consumers
```

The CTE phase propagates common predicates and the union of required columns
from all consumers, then chooses inlining versus shared materialization using
estimated cost. Inlined expression trees must be cloned before mutable column
rewrites. `WITH RECURSIVE` is rejected.

### Derived-table column aliases

`( <subquery> ) AS d (c1, c2)` builds the subquery and renames its output to
`(c1, c2)`. These aliases affect column binding, not whether the subplan is
materialized.

## What the builder never does

- extract equi-keys from `ON`/`WHERE` (keys stay empty / in residuals);
- push predicates onto sources or reorder joins.

These are separate, idempotent passes documented alongside.
