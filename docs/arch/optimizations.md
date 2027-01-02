# Optimizations

Every rewrite qdb performs, in the order it happens: during plan construction,
in the pipeline of plan passes, in the CTE phase that runs after them, and at
lowering/execution time outside the plan altogether. Each entry gives a minimal
query and the plan before and after.

## 1. During plan construction

These run during logical plan construction, before the pipeline passes. The "before" shapes below are what the
straightforward translation would produce; they never exist as a plan.

### 1.1 GROUP BY key narrowing

Keys that are literals, or integer affine expressions `x + c`, `c - x`, `x * c`
over a column that is already a key, are removed: they cannot split a group.
The expression stays in SELECT/HAVING and is computed once per output group.
See [logical_plan_build.md](logical_plan_build.md#functionally-dependent-group-key-narrowing).

```sql
SELECT a, a + 1, count(*) FROM t GROUP BY a, a + 1;
```

```
before                                  after (===== initial =====)
aggregate keys=[a, gb_0]                project (a, col1, col2)
└─ project (a, gb_0 = a + 1)            └─ aggregate keys=[a] aggs=[count_0=count]
   └─ source t.parquet                     └─ source t.parquet
```

A literal key is dropped only when another key survives, so `GROUP BY TRUE` over
an empty input does not silently turn into a global aggregate.

### 1.2 Affine integer aggregates

Aggregates over `a * x + b` (integer `x`, integer literals) are rewritten onto
the base column, and the resulting base slots are deduplicated:

```
sum(a*x + b)   =>  a * sum(x) + b * count(x)
avg(a*x + b)   =>  (a * sum(x) + b * count(x)) / count(x)
count(a*x + b) =>  count(x)
min/max(a*x+b) =>  a * min/max(x) + b        (min and max swap for a < 0)
```

```sql
SELECT sum(c * 2 + 3), avg(c + 10) FROM t;
```

```
before                                            after (===== initial =====)
aggregate aggs=[sum(c*2+3), sum(c+10),            project (col0, col1)
                count(c+10)]                      └─ aggregate aggs=[sum_0=sum, count_0=count]
└─ project (c*2+3, c+10)                             └─ source t.parquet
   └─ source t.parquet
```

Four aggregate arguments collapse into two slots over the raw column, and no
per-row arithmetic is materialized at all.

### 1.3 count(distinct x)

```sql
SELECT count(distinct b) FROM t;
```

```
after (===== initial =====)
project (col0)
└─ aggregate aggs=[count_0=count]
   └─ aggregate keys=[b]          -- distinct as a grouping, no per-group state
      └─ source t.parquet
```

### 1.4 Decorrelation

`IN`/`EXISTS` become semi/anti joins; a correlated scalar subquery becomes a
group-by over the inner relation plus a LEFT join (Apply elimination).
See [decorrelation.md](decorrelation.md).

```sql
SELECT t.a FROM t WHERE t.a IN (SELECT u.a FROM u);
```

```
after (===== initial =====)
project (a)
└─ join left_semi residual (== |t.a| $in_a)
   ├─ source t.parquet
   └─ project ($in_a)
      └─ source u.parquet
```

```sql
SELECT t.a FROM t WHERE t.c > (SELECT avg(v.e) FROM v WHERE v.a = t.a);
```

```
after (===== initial =====)
project (a)
└─ filter (> |t.c| $scalar_0)
   └─ join left [t.a = $corr_0_0]
      ├─ source t.parquet
      └─ project ($corr_0_0, $scalar_0)
         └─ aggregate keys=[v.a] aggs=[sum_0=sum, count_0=count]
            └─ filter (== |v.a| |v.a|)
               └─ source v.parquet
```

The correlated predicate is replaced by an equi-join on the correlation column,
so the subquery is evaluated once per distinct value instead of once per row.
What is left of it inside the subquery is `v.a = v.a`: the outer column was
renamed onto the subquery's own one. `SimplifySelfEquality` (§2.3) removes it.

### 1.5 Aggregates that share a state

Aggregates with the same function over the same argument are computed once.
`avg` is a sum divided by a count, and it shares both with the aggregates next
to it; `stddev_samp` does the same. `count(x)` over a column that cannot be NULL
is `count(*)`.

```sql
SELECT sum(t.x), avg(t.x), count(*) FROM t;   -- x is DOUBLE NOT NULL
```

```
before                                            after (===== initial =====)
aggregate aggs=[sum_0=sum, sum_1=sum,             project (col0, col1, col2)
                count_0=count, count_1=count]     └─ aggregate aggs=[sum_0=sum, count_0=count]
└─ source t.parquet                                  └─ source t.parquet
```

The type of the column decides. A nullable column of a table, any column of the
padded side of an outer join and a sum over an input that may be empty can be
NULL, so their counts stay apart from `count(*)`. An expression written as the
argument keeps a count of its own too: leaving it out could hide an error that
it raises. A column that a subquery computes counts as a column, so its
expression is not computed if nothing else reads it.

## 2. Pipeline passes

The pass order below is the per-plan optimizer sequence. Passes are
idempotent; `AnnotateTypes` re-runs after each structural rewrite.

### 2.1 SimplifyOuterJoins

Outer-join simplification, from Galindo-Legaria and Rosenthal,
[Outerjoin Simplification and Reordering for Query Optimization (ACM TODS 22(1),
1997)](https://doi.org/10.1145/244810.244812); PostgreSQL does the same in
`reduce_outer_joins`. A predicate is *null-rejecting* for a set of columns when
it cannot be TRUE on a row where all of those columns are NULL. The row an outer
join adds for an unmatched row of one input has NULL in every column of the
other input. If a null-rejecting predicate must hold above the join, it drops
all such rows, so the join need not produce them:

| join | the predicate rejects NULLs of | becomes |
|---|---|---|
| `A LEFT JOIN B` | `B` | `A JOIN B` |
| `A RIGHT JOIN B` | `A` | `A JOIN B` |
| `A FULL JOIN B` | `A` | `A LEFT JOIN B` |
| `A FULL JOIN B` | `B` | `A RIGHT JOIN B` |
| `A FULL JOIN B` | `A` and `B` | `A JOIN B` |

The narrower join returns the rows of the outer join without the
null-extended rows that the predicate drops. Nothing else changes: duplicates,
NULL keys, matched rows and empty inputs behave as before, and the predicate
stays in the plan.

The pass runs after column qualification and typing, before
`FlattenInnerJoins`. A join it makes inner then belongs to the surrounding inner
region: DPccp can reorder it, predicate pushdown and equi-key extraction treat
it as an inner join, and runtime filters can enter it. Typing runs again after a
rewrite, because the columns of an input that is no longer null-extended may
become non-nullable.

```sql
SELECT t.c, u.d FROM t LEFT JOIN u ON t.a = u.a WHERE u.d <> 'p';
```

```
before                              after
project (c, d)                      project (c, d)
└─ filter (!= |u.d| "p")            └─ join inner [t.a = u.a]
   └─ join left [t.a = u.a]            ├─ source t.parquet AS t
      ├─ source t.parquet AS t         └─ filter (!= |u.d| "p")
      └─ source u.parquet AS u            └─ source u.parquet AS u
```

The pass walks the plan top-down and carries the predicates that every row of
the current subtree must satisfy to reach the result. A `WHERE` filter adds its
predicate. An inner join passes the predicates from above, its `ON` condition
and its keys to both inputs: the condition filters the pairs. A LEFT or RIGHT
join passes the predicates from above to its preserved input, and its own
condition to the null-extended input, where a row that matches nothing is never
output. A semi or anti join passes the predicates from above to the input it
returns; a semi join also passes its condition to both inputs, an anti join
only to the input it does not return. A FULL join passes nothing. So a join made
inner can make the joins under it inner: in

```sql
SELECT ... FROM a LEFT JOIN b ON a.x = b.x LEFT JOIN c ON b.y = c.y WHERE c.z = 1;
```

the `WHERE` makes the upper join inner, and its `ON` then rejects the NULLs of
`b`. Projections, aggregates, windows, limits, skips and unions stop the walk, so
a predicate above a derived table does not narrow a join inside it. The usual
case is decorrelation (§1.4): the comparison with a scalar subquery value
rejects its NULL, and the decorrelation LEFT join becomes inner.

The null-rejection test follows the NULL semantics of the kernels, which
evaluate an operator, a cast or a function on a NULL argument as NULL, except
for the calls with their own NULL handling. It accepts:

- comparisons, arithmetic, casts, `LIKE` and functions over a column of the
  set, nested to any depth;
- `x IN (...)` when the operand `x` is NULL;
- `IS NOT NULL` of such an expression, and `NOT` of such an expression, which
  is NULL as well;
- `p AND q` when `p` or `q` rejects, `p OR q` only when both do.

It refuses `IS NULL`, `coalesce`, `ifnull`, `nvl`, `nullif`, `CASE`, an `IN`
list that has the column only among its items, `NOT` over anything that may be
TRUE or FALSE on a NULL argument, and any expression it does not know. A
refused predicate keeps the join outer. `IS NULL` on a join key is the
anti-join pattern that `RewriteOuterJoinAsAnti` handles at the end of the
pipeline.

### 2.2 FlattenInnerJoins

Only with the cost-based optimizer (default; `[optimizer] cbo = false` disables it). Collapses a
left-deep inner-join chain into one region so DPccp can reassociate it freely.

### 2.3 SimplifySelfEquality

A filter that compares a column with itself only rejects NULLs, but the
estimator would cost it as an equality of two columns, `1/NDV`. Decorrelation
leaves such a comparison in every correlated scalar subquery (§1.4), so the pass
runs before predicate pushdown and the first `EstimateStats`:

| column | `col = col` becomes |
|---|---|
| non-nullable | `TRUE`; a filter left with nothing else is removed |
| nullable | `col IS NOT NULL` |
| float | unchanged: `NaN = NaN` is false |

```sql
SELECT t.a FROM t WHERE t.c > (SELECT avg(v.e) FROM v WHERE v.a = t.a);
```

```
before                                    after (v.a is non-nullable)
aggregate keys=[v.a] aggs=[...]           aggregate keys=[v.a] aggs=[...]
└─ filter (== |v.a| |v.a|)                └─ source v.parquet AS v
   └─ source v.parquet AS v
```

Only plain column references are matched, and only along the AND/OR spine of a
filter predicate. There a NULL result and FALSE both drop the row, so
`(v.a = v.a AND p) OR q` may become `(v.a IS NOT NULL AND p) OR q`. Under `NOT`
or any other operator the comparison is kept: `NOT (NULL = NULL)` is unknown,
while `NOT (v.a IS NOT NULL)` would be true.

A comparison that is kept is estimated by `EstimateStats` as the non-NULL
fraction of the column, never through its NDV.

### 2.4 FuseAggregates

```sql
SELECT (SELECT count(*) FROM orders WHERE o_totalprice < 1000) AS small,
       (SELECT sum(o_totalprice) FROM orders WHERE o_totalprice >= 400000) AS large;
```

Each subquery is an aggregate of one group, so exactly one row, and a cross join
with it only adds its columns. Such inputs of one cross join that read the same plan
through different filters, `p` and `q` here, become one aggregate over one read:

```
before                            after
cross join                        aggregate [count($arg_0), sum($arg_1)]
├─ aggregate [count(*)]           └─ project ($arg_0 = CASE WHEN $mask_0 THEN 1 END, $arg_1 = ...)
│  └─ filter p                       └─ project (o_totalprice, $mask_0 = p, $mask_1 = q)
│     └─ source orders                  └─ filter p OR q
└─ aggregate [sum(o_totalprice)]           └─ source orders
   └─ filter q
      └─ source orders
```

The functions skip the NULL of a row whose mask is false. A condition that all the
filters share is in no mask: the read is filtered by the OR of the masks AND the shared
conditions. Plans are the same when they are equal trees of table reads and inner joins,
whatever filters lie between. Aggregates by equal keys above them fuse in turn, as
`count(DISTINCT x)` needs (§1.3): the aggregate by `x` also counts the rows of each
mask, and `count > 0` is the mask one level up.

The subqueries stay apart when

- the conditions that they do not share read two tables: a join condition is no key in the
  OR, and with conditions on different tables the join also takes rows that no subquery
  asks for, those that pass one condition of each;
- a condition that they do not share can fail (the test of §4.13): nothing guards it on
  the rows of another subquery. A shared one may fail, as the OR stands before it;
- their conditions on a table keep different row groups of it (§4.1), like "today" and
  "yesterday" of a table ordered by date: one read would take the columns of both from
  the row groups of both.

The pass runs before pushdown and join ordering, while equal query blocks are equal trees.

This is the fusion of Bruno et al., "Computation Reuse via Fusion in Amazon Athena"
(ICDE 2022, doi:10.1109/ICDE53745.2022.00166), with the predicate fusion of Bruno et
al., "Optimizing Queries with Approximate Common Subexpressions" (PVLDB 20(3), 2026,
doi:10.14778/3860016.3860028). Both assume expressions that cannot fail.

### 2.5 PushDownPredicates

A conjunction above a join is split per side: conjuncts referencing only one
side sink onto that side, the rest stays above as a residual. This is the
"correlated filter" case — the shared condition is not lost, it is left on top.
See [predicate_pushdown.md](predicate_pushdown.md).

```sql
SELECT t.a, u.d FROM t, u WHERE t.a = u.a AND t.c > 20 AND u.d <> 'p';
```

```
before                                          after
filter (&& (&& (== t.a u.a) (> t.c 20))         filter (== |t.a| |u.a|)
        (!= u.d "p"))                           └─ join inner
└─ join inner                                      ├─ filter (> |t.c| 20)
   ├─ source t.parquet AS t                        │  └─ source t.parquet AS t
   └─ source u.parquet AS u                        └─ filter (!= |u.d| "p")
                                                      └─ source u.parquet AS u
```

A conjunct that mentions both sides cannot sink and stays on top:

```sql
SELECT t.a FROM t, u WHERE t.a = u.a AND t.c > 20 AND t.c + u.a > 25;
```

```
after
filter (&& (== |t.a| |u.a|) (> (+ |t.c| |u.a|) 25))   -- residual, both sides
└─ join inner
   ├─ filter (> |t.c| 20)                             -- sank
   │  └─ source t.parquet AS t
   └─ source u.parquet AS u
```

The pass also pushes into derived tables and factors disjunctions
: from
`(a=1 AND x) OR (a=1 AND y)` it extracts the common `a=1` so it can sink.

**Through the keys of an outer join.** A null-rejecting conjunct pushed onto
the preserved side of a LEFT or RIGHT join is also copied onto the
null-extended side when the `ON` equates its columns with null-extended columns:
rows the copy drops cannot match a preserved row. See
[predicate_pushdown.md](predicate_pushdown.md#processouterjoin-left--right--full).

```sql
SELECT s.k, r.n FROM s LEFT JOIN r ON r.k = s.k WHERE s.k = 1;
```

```
before                              after
filter (== |s.k| 1)                 join left [s.k = r.k]
└─ join left [s.k = r.k]            ├─ filter (== |s.k| 1)
   ├─ source s AS s                 │  └─ source s AS s
   └─ source r AS r                 └─ filter (== |r.k| 1)
                                       └─ source r AS r
```

**Into UNION ALL branches, with dead-branch elimination.** `ProcessUnion`
 rewrites each pushed conjunct into the branch's own column
names, substitutes *closed* projections — a branch column whose expression
references no input, such as a constant tag — and const-folds the result. A
conjunct folding to `false` kills the branch outright; one folding to `true`
needs no filter in that branch. The branches already have the column names and
types of the union (`AlignSetOpBranches`, §5), so a conjunct computes in a branch
as it does above the union, and a killed branch takes no name or type with it. An
example is a `UNION ALL` over store/catalog/web sales with a `sale_type` tag:

```sql
SELECT x.a
FROM (SELECT t.a AS a, 's' AS tag FROM t
      UNION ALL
      SELECT u.a AS a, 'c' AS tag FROM u) AS x
WHERE x.tag = 's';
```

```
before                                      after
filter (== |x.tag| "s")                     project (x.a, x.tag)
└─ project (x.a, x.tag)                     └─ project (a, tag)
   └─ union-all                                └─ source t.parquet AS t
      ├─ project (a, tag)
      │  └─ source t.parquet
      └─ project (a, tag)
         └─ source u.parquet
```

The `u` branch, the union and the filter all disappear.

### 2.6 ReorderJoins

Turns a cross-join chain into a connected order, threading equalities down the
chain; with the CBO on, DPccp picks the order by estimated cost using
`EstimateStats` cardinalities. Equalities implied by an inner join region
also connect relations in its search. Every join it considers is estimated
by the rules that estimate the plan, residuals included, and a set of
relations keeps the largest estimate of its splits.
See [join_reorder.md](join_reorder.md).

Column demand is propagated before cost-based enumeration, so unused source
payload does not inflate a join input's width. Predicate-only columns remain
available to the scan and filter but do not widen the filter's output. Columns
needed by join equalities and final results remain demanded. Pruning runs again
after rewrites and type annotation restore the operator schemas.

```sql
SELECT t.a FROM t, v, u WHERE t.a = u.a AND u.a = v.a;   -- v listed between the joined pair
```

```
before                            after
join inner                        join inner
├─ join inner                     ├─ join inner
│  ├─ source t AS t               │  ├─ source t AS t     (rows≈6)
│  └─ source v AS v               │  └─ source u AS u     (rows≈4)   -- pulled up
└─ source u AS u                  └─ source v AS v        (rows≈3)
```

### 2.7 ExtractEquiJoins

Lifts equalities out of the residual filter into join keys, using equivalence
classes: `t.a = u.a AND u.a = v.a` yields a key for the upper join even though
no conjunct mentions `t.a = v.a` directly.

```sql
SELECT t.a FROM t, u, v WHERE t.a = u.a AND u.a = v.a AND t.a > 1;
```

```
before                                        after
filter (&& (== t.a u.a) (== u.a v.a))         join inner [t.a = v.a]
└─ join inner                                 ├─ join inner [t.a = u.a]
   ├─ join inner                              │  ├─ filter (> |t.a| 1)
   │  ├─ filter (> |t.a| 1)                   │  │  └─ source t AS t
   │  │  └─ source t AS t                     │  └─ source u AS u
   │  └─ source u AS u                        └─ source v AS v
   └─ source v AS v
```

Note the filter `t.a > 1` reaching the `t` leaf: the class `{t.a, u.a, v.a}`
also lets a predicate on one member be replayed on the others.

**Derived per-side filters from a disjunction.** A residual conjunct that
touches both sides is additionally *weakened* into a one-sided necessary
condition by `DeriveSideFilter` : in every disjunct it keeps
only the atoms over that side and re-ORs them. If any disjunct constrains the
side with nothing, no condition can be derived and nothing is pushed. The
original disjunction stays as the join residual — the derived filter is
necessary but not sufficient.

```sql
SELECT t.a FROM t, u
WHERE t.a = u.a
  AND ((t.b = 'x' AND u.d = 'p') OR (t.b = 'y' AND u.d = 'q'));
```

```
before                                            after
filter (&& (== t.a u.a)                           join inner [t.a = u.a] residual
        (|| (&& (== t.b "x") (== u.d "p"))            (|| (&& (== t.b "x") (== u.d "p"))
            (&& (== t.b "y") (== u.d "q"))))            (&& (== t.b "y") (== u.d "q")))
└─ join inner                                     ├─ filter (|| (== |t.b| "x") (== |t.b| "y"))
   ├─ source t.parquet AS t                       │  └─ source t.parquet AS t
   └─ source u.parquet AS u                       └─ filter (|| (== |u.d| "p") (== |u.d| "q"))
                                                     └─ source u.parquet AS u
```

A pair of nations in either order has this shape:

```sql
AND ((n1.n_name = 'FRANCE' AND n2.n_name = 'UNITED KINGDOM')
  OR (n1.n_name = 'UNITED KINGDOM' AND n2.n_name = 'FRANCE'))
```

Each `nation` scan gets `n_name = 'FRANCE' OR n_name = 'UNITED KINGDOM'`, so 23
of 25 nations — and everything joined through them — are dropped before the
join, while the pairing condition is still enforced by the residual above.

**Expression keys.** An equality whose operands each read only one input, at
least one through an expression, is a key too. A projection below the join
computes the expression on its own input as a new column, and the join hashes
that column like any key. The equalities of two columns in the `ON` of an outer
join become keys here too. Without the key, the residual compares every pair of
rows. A join on zip prefixes is an example.

```sql
SELECT s_store_sk FROM store, v1 WHERE substr(s_zip, 1, 2) = substr(v1.ca_zip, 1, 2);
```

```
before                                        after
join inner residual                           join inner [$join_expr_0 = $join_expr_1]
     (== (call substr |store.s_zip| 1 2)      ├─ project (store.s_store_sk, $join_expr_0)
         (call substr |v1.ca_zip| 1 2))       │  └─ source store AS store
├─ source store AS store                      └─ project ($join_expr_1)
└─ source v1 AS v1                               └─ source v1 AS v1
```

The new column behaves as a column key in every join type that keys columns:
`CoerceJoinKeys` casts both sides to their common type, a NULL value matches
nothing, as `=` behaves, and a semi or anti join projects the column away from
its output again. Two numbers whose common DECIMAL type would need more than 38
digits are not a key: the residual compares them. The column has no statistics,
so the join is estimated with the default key NDV, like a cast key. An operand
that reads both inputs stays in the residual.

### 2.8 PushDownSemiJoins

A semi join whose keys touch one side of an inner join below it is pushed onto
that side, so the semi filter shrinks the input before the inner join runs.

```sql
SELECT t.a FROM t, v WHERE t.a = v.a AND EXISTS (SELECT 1 FROM u WHERE u.a = t.a);
```

```
before                              after
join left_semi [t.a = u.a]          join inner [t.a = v.a]
├─ join inner [t.a = v.a]           ├─ join left_semi [t.a = u.a]
│  ├─ source t AS t                 │  ├─ source t AS t
│  └─ source v AS v                 │  └─ source u AS u
└─ source u AS u                    └─ source v AS v
```

Semi and anti joins stacked over one input commute: each keeps or drops a row
of that input on its own. This is their l-asscom property in Moerkotte, Fender
and Eich, [On the Correct and Complete Enumeration of the Core Search Space
(SIGMOD 2013)](https://doi.org/10.1145/2463676.2465314). Let s be the estimated
share of the input rows a join keeps and c the cost the join cost model charges
it per row it reads. The stack runs in ascending rank (s - 1) / c. For
independent shares this order minimizes the model's cost of the stack, by the
adjacent sequence interchange argument of Ibaraki and Kameda, [On the Optimal
Nesting Order for Computing N-Relational Joins (ACM TODS 9(3),
1984)](https://doi.org/10.1145/1270.1498), and Hellerstein and Stonebraker,
[Predicate Migration (SIGMOD 1993)](https://doi.org/10.1145/170035.170078). Ties
keep the order of the query. A join the model cannot cost ends the stack: one
whose build side has no estimate, or a nested loop without keys, whose cost per
row the model does not charge. The joins above it are ordered as a stack over
it, and the joins below it as a stack of their own; a stack over an input
without an estimate keeps its order. The later joins probe, and build their
runtime filters from, only the survivors of the earlier ones.

```sql
SELECT id FROM t WHERE EXISTS (SELECT 1 FROM s WHERE s.k = t.id)
  AND NOT EXISTS (SELECT 1 FROM w WHERE w.k = t.id);
```

```
before                              after
join left_anti [t.id = w.k]         join left_semi [t.id = s.k]
├─ join left_semi [t.id = s.k]      ├─ join left_anti [t.id = w.k]
│  ├─ source t AS t                 │  ├─ source t AS t
│  └─ source s AS s                 │  └─ source w AS w
└─ source w AS w                    └─ source s AS s
```

### 2.9 PushDownLimits

`LIMIT` sinks through row-preserving projections down to the source, so the scan
stops early instead of after the whole projection chain.

```sql
SELECT x.a FROM (SELECT t.a AS a, t.c AS c FROM t) AS x LIMIT 2;
```

```
before                    after
limit                     project (a)
└─ project (a)            └─ project (x.a)
   └─ project (x.a)          └─ project (a)
      └─ project (a)            └─ limit
         └─ source t                └─ source t AS t
```

`OFFSET m` is an operator of its own, `skip m`: it drops the first `m` rows of its
input. `LIMIT n OFFSET m` starts as `limit n` over `skip m`. The query needs only the
first `n + m` rows, so the pass puts `limit n + m` below the skip. With `ORDER BY` this
limit stands over the sort, and the next pass (§2.10) makes one top-sort of the two, as
it does without `OFFSET`:

```sql
SELECT a FROM t ORDER BY c LIMIT 10 OFFSET 5;
```

```
before                                 after both passes
limit 10                               project (a)
└─ skip 5                              └─ skip 5
   └─ project (a)                         └─ top-sort [__sort_0 asc] limit 15
      └─ sort [__sort_0 asc]                 └─ project (a, __sort_0)
         └─ project (a, __sort_0)               └─ source t AS t
            └─ source t AS t
```

The top-sort keeps 15 rows, and the skip drops the first 5 of them.

`LIMIT 0` stays above the skip, where it reads nothing. `OFFSET` without `LIMIT` is the
skip alone, over a full sort. That sort stays even in a subquery whose order nothing
reads, because it decides which rows the skip drops.

### 2.10 ApplyTopSort

`limit(sort(...))` collapses into a single top-K operator, which keeps a bounded
heap instead of materializing and sorting the whole input.

```sql
SELECT a FROM t ORDER BY c DESC LIMIT 2;
```

```
before                                 after
limit 2                                project (a)
└─ sort [__sort_0 desc]                └─ top-sort [__sort_0 desc] limit 2
   └─ project (a, __sort_0)               └─ project (a, __sort_0)
      └─ source t AS t                       └─ source t AS t
```

### 2.11 ApplyWindowTopK

A filter that bounds a ranking window (`rank`, `row_number`) by a constant, such
as `rank <= 3`, keeps only the rows of the first ranks of each partition. The
pass gives the window that bound: the window keeps only the rows that its
ranking function ranks at most `K` and computes its functions over them. Those
rows lead their partitions in sorted order, so they rank the same as over all
rows; the filter stays and decides the final rows. It applies when every
function of the window is a ranking one and a conjunct is `f <= K`, `f < K`,
`K >= f`, `K > f` or `f = K` for a `rank` or `row_number` column `f` and a
constant `K`; of several such conjuncts the smallest `K` wins. A `dense_rank`
bound gives none: it would keep more rows than `rank` does. Without `ORDER BY`
every row is a peer, so only `row_number` qualifies.

A bounded window does not sort its whole input. Whenever the rows that arrived
since its last compaction reach both 16384 and the number of rows it kept, it
sorts them together with the kept rows and keeps the first `K` ranks of each
partition. With few partitions it holds a few times `K` row ids per partition,
sorts runs that fit in the cache and materializes only the rows it keeps; the
arrived batches stay in its row store until the end. A compaction that keeps
most of its rows (many small partitions) stops further ones, and the input is
sorted once at its end.

When an exchange separates the window from its input lanes (a hash shuffle, a
gather, or the key ranges of the
[range scheme](https://github.com/QumirLabs/qumirdb/wiki/Window-parallelism)), the
lowering adds a partial phase on every input lane, as two-phase aggregation
does: a copy of the window without functions that keeps the first `K` ranks of
the lane's own rows. A row whose rank among the rows of its lane is already
above the bound cannot reach a lower rank once all lanes meet, so the exchange
and the window behind it see only the rows that may pass. Without an exchange
(one input lane, or lanes that hold whole partitions) there is no partial
phase, which would only sort the rows that the window sorts again. A key range
continues the ranks of the ranges before it, so there only the partial phase
keeps a top `K`.

```sql
SELECT id, r FROM (SELECT id, rank() OVER (PARTITION BY id % 3 ORDER BY d9) AS r FROM t) WHERE r <= 3;
```

```
before                          after
filter (<= w_0 3)               filter (<= w_0 3)
└─ window fns=[w_0=rank]        └─ window rank top=3 fns=[w_0=rank]
   └─ project                      └─ project
      └─ source t                     └─ source t
```

```text
one input lane:  input[1] -> window rank top=3[1]
N input lanes:   input[N] -> window partial rank top=3[N] -> repartition(partition keys, N -> P)
                          -> window rank top=3[P]
```

### 2.12 ApplyColumnPruning

Narrows each operator's required input columns, which for a Parquet source means
fewer column chunks are read. It does not change the tree shape, so it shows up
in the cost annotation rather than in the printed operators:

```sql
SELECT t.a FROM t, u WHERE t.a = u.a;
```

```
before pruning                          after pruning
source t.parquet AS t (cost≈192)        source t.parquet AS t (cost≈48)
source u.parquet AS u (cost≈96)         source u.parquet AS u (cost≈32)
```

`t` has three columns and only `a` survives; the scan cost drops fourfold.

## 3. CTE phase

Runs once after every plan (main plus each definition) has been optimized.

### 3.1 PushConsumerPredicatesIntoDefinitions / PropagateCteDemands

A definition is optimized as its own plan, so a consumer's filter first stops
at its `cte-ref`. This pass then pushes consumer filters into the definition
with the regular predicate pushdown. The filter of a single reference moves
into the definition whole: its rows belong to that one consumer, so the
predicate goes as deep as in the same query written with a derived table. The
definition keeps the join order it got without the predicate. With several
references the definition gets the disjunction of their filters, which keeps
every row some consumer needs, and each consumer keeps its own filter.
Consumers go before the definitions they read, so a predicate pushed into one
definition goes on into the definitions it references.

```sql
WITH s AS (SELECT d.y AS y, f.item AS item, sum(f.q) AS q
           FROM f JOIN d ON f.dk = d.k GROUP BY d.y, f.item)
SELECT * FROM s WHERE y = 2000;
```

```
before (projections omitted)            after
filter (== y 2000)                      aggregate keys=[d.y, f.item]
└─ aggregate keys=[d.y, f.item]         └─ join inner [d.k = f.dk]
   └─ join inner [d.k = f.dk]              ├─ filter (== |d.y| 2000)
      ├─ source d AS d                     │  └─ source d AS d
      └─ source f AS f                     └─ source f AS f
```

The filter passes the aggregate because it constrains a grouping key, then
reaches the `d` scan, where row-group pruning and the join's runtime filter
pick it up.

The definition's output schema is then narrowed to the union of what consumers
demand.

### 3.2 ApplyLateMaterialization

After CTE demand is known, QDB knows the final columns for each plan. For a
wide query with a small limit, QDB can read only the filter and sort columns
first. It fetches the other columns after the limit. The default limit
threshold is 100 rows. The eager scan estimate must be at least 2x the late
estimate. See [late_materialization.md](late_materialization.md).

### 3.3 ChooseCteReuse / ApplyCteReuse

Cost-based: a definition used once (or cheap enough to recompute) is inlined,
otherwise it stays a materialized `cte-ref` shared by consumers.

The references to a shared definition read the same rows, so one that can give
other rows in a second run is materialized at any cost: its plan, or that of a
definition it reads, has a limit, a skip, a top-sort or a window. Which rows a limit
takes or a skip drops, or a sort puts first among ties, depends on the order its input
arrives in.

With runtime filters on, each inlined copy is costed under the filters that
`AttachRuntimeFilters` would place inside it: its placement choice sees the
reference as its definition's plan, but not the references inside that plan.
Attach decides the copy's own joins after it places the enclosing join's filter,
so a copy's join that publishes a filter from the input the first one reaches
carries it into its other input. The operators above a filter's target do their
work only for the rows the filter keeps. Every copy still reads its scans in
full. Costs count bytes, and a scan decompresses, decodes and tests a byte that an
aggregate whose groups fit the cache only adds to a state, so the copy keeps the
share of the definition's cost with the scans weighted higher. An aggregate with
more groups costs more than its scan; the weight then overrates the copy, which
favors the spool. A filter that stays on the copy's output saves nothing inside
it. A spool gets no such filter, because it is complete before
any reference reads it. This extends the per-reference costing of
[El-Helw et al., "Optimization of Common Table Expressions in MPP Database
Systems" (PVLDB 8(12), 2015)](https://doi.org/10.14778/2824032.2824068), where
an inlined copy can use the predicates of its own context, to predicates that
exist only at run time ([Ives and Taylor, "Sideways Information Passing for
Push-Style Query Processing" (ICDE 2008)](https://doi.org/10.1109/ICDE.2008.4497486)).

```sql
WITH w AS (SELECT a, c FROM t) SELECT w.a FROM w, u WHERE w.a = u.a AND w.c > 20;
```

```
before (single use)                     after
join inner [w.a = u.a]                  join inner [w.a = u.a]
├─ project (w.a)                        ├─ project (w.a)
│  └─ filter (> c 20)                   │  └─ filter (> c 20)
│     └─ cte-ref #0                     │     └─ project (a, c)        -- inlined
└─ source u AS u                        │        └─ source t AS t
                                        └─ source u AS u
```

### 3.4 ApplyEagerAggregation

When one input of a join holds many rows per group, an aggregate over the join
is computed in two steps. That input is aggregated first, by every column the
plan above reads from it, and the aggregate above the join merges the states:
`count` by `sum`, and `sum`, `min` and `max` by themselves. The join, the
projections and the final aggregate then read one row per group instead of
every row. This is the eager group-by of [Yan and Larson, "Eager Aggregation
and Lazy Aggregation" (VLDB 1995)](https://www.vldb.org/conf/1995/P345.PDF).

```sql
SELECT c.id, c.name, sum(s.amount) AS total, count(*) AS n
FROM sales s JOIN customer c ON s.customer_id = c.id GROUP BY c.id, c.name;
```

```
before
aggregate keys=[c.id, c.name] aggs=[sum_0=sum, count_0=count] (rows≈50)
└─ join inner [c.id = s.customer_id] build=left (rows≈1000)
   ├─ source customer AS c (rows≈50)
   └─ source sales AS s (rows≈1000)

after
aggregate keys=[c.id, c.name] aggs=[sum_0=sum, count_0=sum] (rows≈50)
└─ join inner [c.id = s.customer_id] build=right (rows≈50)
   ├─ source customer AS c (rows≈50)
   └─ aggregate keys=[s.customer_id] aggs=[$preagg_0=sum, $preagg_1=count] (rows≈50)
      └─ source sales AS s (rows≈1000)
```

The answer is the same because the rows of one group of the preaggregate agree
on every column that the plan above reads. A join or a filter above keeps or
drops them together and pairs them with the same rows of the other input, so
they all fall into the same final groups, each as often as the group's row
does. Two sales rows of customer 7 with amounts 10 and 20 become one row with
the states (30, 2). If customer 7 matches three rows above, the final group
gets (30, 2) three times, the same sum 90 and count 6 as from the six joined
rows. The key of the preaggregate is the whole set of columns read above: group
keys, join keys and the columns of filters and of join conditions.

The preaggregate goes below inner, LEFT and RIGHT joins: to either input of an
inner join and to the preserved input of an outer join. The null-padded input
of a LEFT or RIGHT join also takes it when every argument is a plain column of
that input. A padded row has no
group below the join, so its states are NULL, as the column is, and a count
that sums only NULLs is turned into zero above the aggregate. The preaggregate
can sit below several joins and below `ROLLUP`, the second step of
`count(DISTINCT)` and a `DISTINCT`, where it only removes duplicates.

The pass leaves the plan alone when:

- an argument reads columns of both inputs of a join, or the join is FULL;
- a semi or anti join lies between the aggregate and the input. The answer
  would be right there too, but the number of groups above such a join is not
  estimated, and the cost rule below would compare with a number that is too
  high;
- an argument on the padded input is `count(*)`, a constant or an expression,
  which are not NULL for a padded row;
- an argument is an expression that can fail, such as a division: the
  preaggregate would compute it for rows that the join drops;
- a key of the preaggregate is a float: `0.0` and `-0.0` are one group, while
  an expression above can tell them apart;
- nothing above reads a column of the input, so the preaggregate would have no
  key and would return a row for an empty input;
- an argument is an expression of a projection below that reads a computed
  column twice: put in place of each read, it would double at every such
  projection;
- the aggregate reads a stream or HOP windows.

It also has to pay. The estimates must promise at least eight rows per group,
the reduction the [partial phase](#410-partial-aggregate-decided-at-run-time)
asks of itself, and every key must have statistics: a guessed distinct count
is no evidence.

The preaggregate must not have more groups than the aggregate above. A lookup
into a hash table is a random access, which misses the caches and the TLB more
once the table outgrows them, at every level of the memory hierarchy
([Manegold, Boncz and Kersten, "Generic Database Cost Models for Hierarchical
Memory Systems" (VLDB 2002)](https://doi.org/10.1016/B978-155860869-6/50025-1)).
So a preaggregate with a larger table than the one the aggregate above keeps is
refused. With a table no larger, the path between the two counts as saved. This
is a bound and not a promise: the preaggregate keeps a table for each scan lane,
and a query that only groups by the join key can run slower with it. Sales
of 2M customers grouped by customer before the join with `customer` qualify
when the query groups by the customer: both tables hold 2M groups. When it
groups by one of 25 regions they do not: the join and a table of 25 groups can
be cheaper than a table of 2M.

Then the rows the operators above no longer read must outweigh the rows the
preaggregate reads, and one more read of them when the arguments are computed
first. An inner join that is estimated to keep few rows of the input therefore
keeps its plan. Among
several places the pass takes the one that saves the most. It runs after the
CTE reuse decision, on the inlined copies and on the plans that are
materialized: that decision weighs the runtime filters that reach the scans of
a copy, and a preaggregate would hide from it the join they save.

A join above can still send its runtime filter to the scan. The join key is a
key of the preaggregate, so the filter passes it when the estimate of the rows
it drops pays for testing every row of the scan.

### 3.5 DropIdentityProjections

Pruning can leave a projection that passes every column of its input on unchanged:
the same names, order and types, and no expressions. It computes nothing, but a
consumer that runs its input as tasks of its own (a join input, a shuffled or
gathered aggregate) would run it as one more task per lane. The last plan pass
removes such projections. It runs after CTE reuse and runtime filter placement,
whose costs count a projection as work, so it changes no cost-based decision. A
projection that drops columns stays, because a join or a shuffle would otherwise
carry the dropped columns.

```sql
SELECT a FROM l INTERSECT SELECT a FROM r;
```

```
before                                  after
join left_semi [a IS NOT DISTINCT ...]  join left_semi [a IS NOT DISTINCT ...]
├─ project (a)                          ├─ aggregate keys=[a]
│  └─ aggregate keys=[a]                │  └─ project (a)
│     └─ project (a)                    │     └─ source l AS l
│        └─ source l AS l               └─ aggregate keys=[a]
└─ project (a)                             └─ project (a)
   └─ aggregate keys=[a]                      └─ source r AS r
      └─ project (a)
         └─ source r AS r
```

## 4. Outside the plan pipeline

### 4.1 Parquet row-group pruning

`AttachRowGroupPredicates` runs after the CTE phase and attaches a conservative
predicate *hint* to the source; scheduler lowering evaluates it against each
row group's min/max/null metadata and skips whole groups. The row-level filter
is deliberately kept — the hint is allowed to be imprecise.

```sql
SELECT a FROM t WHERE c > 40;
```

```
before                              after
filter (> |t.c| 40)                 filter (> |t.c| 40)
└─ source t.parquet AS t            └─ source t.parquet AS t row-groups (> |t.c| 40)
```

See [predicate_pushdown.md](predicate_pushdown.md#parquet-row-group-pruning).

A join's runtime filter also prunes row groups at run time. Its build lanes
record the smallest and largest value of each integer join key, and the morsel
scans below the filter's deepest consumer placement skip the row groups whose
statistics of the probe key column miss that range (DECIMAL keys compare
unscaled), as small materialized aggregates skip buckets (G. Moerkotte, "Small
Materialized Aggregates: A Light Weight Index Structure for Data Warehousing",
VLDB 1998, pp. 476-487, [pdf](https://www.vldb.org/conf/1998/p476.pdf)). A scan
checks each morsel it takes once the filter is published.

### 4.2 Scan splitting

With the threaded scheduler a Parquet source is split into up to `[scan] max_tasks`
independent row-group ranges, which is what creates the parallel lanes every
optimization below builds on. A single-row-group file yields one lane, and the
parallel variants then do not apply. The lanes of a scan take the ranges'
row groups in morsels from a shared queue, so a lane that falls behind does not
hold up the scan.

Without an explicit limit, each source is sized after column and row-group
pruning: one task per 1,048,576 rows or 64 MiB of uncompressed selected-column
data, whichever yields more tasks. The limit is capped at the number of row
groups and at the worker count for sources feeding a join, or twice the worker
count otherwise. Single-threaded execution stays serial by default. Positive
`max_tasks` values preserve the explicit limit. See
[Scan parallelism](scan_parallelism.md).

A pipeline runs each batch in cache-sized windows. A scan lane that it reads
one-to-one runs in its task and decodes a batch a window at a time.

### 4.3 Hash-shuffled grouped aggregate

Always on for a grouped aggregate over parallel input: the input is shuffled by
group key into partition-local tables, each of which computes complete groups.

```sql
SELECT a, sum(c) FROM big GROUP BY a;    -- --scheduler:mode=threaded --scheduler:workers=4 --scan:max_tasks=4
```

```
single scheduler                     threaded
conn blocking-input   src=1 dst=1    conn aggregate-shuffle-input one-to-one  src=4 dst=4
                                     conn final-gather           gather       src=2 dst=1
```

### 4.4 Global aggregate cascade — `[aggregate] cascade_global`, `auto` by default

An ungrouped aggregate over parallel input can gather every lane into a
*single* aggregate task: the scan is parallel, the fold is not. The cascade builds
`partial[N] → gather → combine[1]` instead, where `combine` turns `count` into a
`sum` of per-lane counts.

```sql
SELECT sum(c) FROM big;   -- --scheduler:mode=threaded --scheduler:workers=4 --scan:max_tasks=4
```

```
cascade_global = false                         cascade_global = true
nodes: 11, connections: 4                      nodes: 15, connections: 5
conn blocking-input-gather gather src=4 dst=1  conn aggregate-cascade-input  one-to-one src=4 dst=4
                                               conn aggregate-cascade-gather gather     src=4 dst=1
```

The cascade costs a second compiled program, one task per lane and a gather
of the partial states, a price that does not grow with the input, while the
serial fold it removes does. `auto` therefore cascades when the estimated input
of the aggregate reaches `[aggregate] partial_min_input_rows`, the same bound as
the grouped partial aggregate of [Aggregation](aggregation.md), and gathers the
lanes below it or without an estimate; `true` and `false` force one shape.

### 4.5 Parallel grouping sets

ROLLUP/GROUPING SETS over parallel input always use `partial → shuffle →
combine`, keyed by a synthetic `$grouping_id` so masked-NULL sets stay
distinct. Unlike the global cascade this one is not behind a flag. Each partial
reads its input once into the finest sets and folds every coarser set from the
groups of its smallest superset ([Aggregation](aggregation.md#grouping-sets)).

### 4.6 Asymmetric hash join

The inner join starts symmetric — both sides build and probe — and switches to
probe-only streaming for the remaining side as soon as one input is exhausted,
which is normally the smaller one. This adaptation requires no cardinality
estimate. Lowering instead chooses build-first execution of the smaller input
when both inputs of an inner equi-join without a residual have estimates (with
a residual or on the symmetric table only when one is estimated ten times
smaller), or when a runtime filter requires its completion first.

LEFT/RIGHT outer joins build the input with the smaller estimate and stream
the other. A null-supplying build side lives in the row join table, which emits
each unmatched stream row at once with NULLs for the build columns, so the
preserved input is never stored. A preserved build side marks each build row
only after its residual accepts a match, and at stream EOF the unmarked build
rows are emitted once with NULLs for the absent side. A residual or runtime
filter requires the preserved build side. Building first delays the probe input
but avoids retaining and hashing it; outer joins without estimates and FULL
joins keep the symmetric path. A FULL join with a residual marks matched rows
on both sides of that path.

Semi and anti joins choose among the same three options with the inner join's
margin. A right build side stores the distinct right keys and emits each left
stream row once at its probe. A left build side stores the left rows, marks the
ones the right stream matches, and emits the marked (semi) or unmarked (anti)
rows when the stream ends, so a small outer query never hashes its large
subquery. The symmetric path stores the left rows and the distinct right keys.
A residual requires the left build side, whose marks only accepted pairs set.
See [join.md](join.md).

During physical lowering, a join, grouped aggregate or window whose input is
already hash-partitioned on its keys reads that input lane to lane instead of
shuffling it.

The runtime filter pass can use left build keys to drop right rows before
repartitioning in a semi join, including one with a residual, or an anti
join with a residual. Those right rows cannot mark any left row as matched.
The join still checks key equality and the residual and makes its original
per-row decision for every left row.

```
SELECT big.c, u.d FROM big, u WHERE big.a = u.a;   -- threaded, 4 scan tasks

conn join-left-input   one-to-one   src=4 dst=4     -- big: 4 lanes
conn join-right-input  one-to-one   src=1 dst=1     -- u: 1 lane
```

### 4.7 Kernel fusion and the JIT object cache

All kernels of one query are compiled as a single fused module, with shared
helpers deduplicated. The persistent JIT object cache reuses eligible objects, but
planning, frontend work, query-specific emission, and linking still remain.
The cache finds an object by the name of its function, not by its body, so its key
also holds a fingerprint of every source that decides the body: the oz libraries,
the C++ kernel generators and the Qumir compiler. The build computes the
fingerprint into a constant; nothing is hashed at run time.
See [kernel-compilation-phases.md](kernel-compilation-phases.md).

### 4.8 Arena allocation for string aggregation keys

Group keys of string type are copied into a bump arena owned by the hash table
instead of individually allocated, so building a table over many distinct string
keys does not turn into a malloc storm. See [aggregation.md](aggregation.md).

### 4.9 Row layout of the aggregate table

A grouped aggregate task starts as a swiss table, which keeps one array per state
word. When its groups outgrow the cache, the table moves at its next rehash to
rows: a group's key and states in one arena row behind salted 8-byte entries, so
an update touches about two cache lines instead of three plus one per state word.
The estimated groups only size the entries of the move. A string key is a handle
in the row with its bytes in the table's arena; string reducers stay swiss, as
does a grouping without aggregates. See
[aggregation.md](aggregation.md#hash-table).

### 4.10 Partial aggregate decided at run time

A direct scan with clustered integer keys can use
[partial sums over adjacent keys](aggregation.md#partial-sums-over-adjacent-keys)
before the repartition. The final aggregate combines the partial sums with
the ordinary grouping rules.

A grouped aggregate over parallel input gets a lane-local partial phase before
the repartition unless statistics rule it out: the keys that have statistics
already estimate fewer than 8x fewer groups than rows (a key without statistics
can only add groups). When no key has statistics, as for a computed key, the
partial phase judges its own reduction on a sample of its input and hands
rows through as single-row partial states when a group holds fewer than eight
rows on average; its table emits its groups and restarts at a group bound. The
final phase merges emitted groups and passed-through rows alike, so results do
not depend on the decision. See
[aggregation.md](aggregation.md#adaptive-partial-phase).

```sql
SELECT regexp_replace(url, '^https?://([^/]+)/.*$', '\\1') AS host, count(*)
FROM hits GROUP BY host;   -- the key has no NDV: partial[N] -> repartition -> final[P]
```

### 4.11 Long constant IN lists

Kernel expansion turns `x IN (c1, ..., cn)` into an OR of `x = ci`, and LLVM takes
time superlinear in n to compile the chain. For a long list, the expansion
sorts the distinct constants into a table written into a string literal of the
kernel, and the predicate becomes a branch-free binary search over it
(`qdb_in_sorted_*` in `qumirdb.oz`): compilation no longer depends on n, and a row
costs O(log n) comparisons. A step of the search costs more than a comparison with
a constant, above all for strings, which the search compares in order. So shorter
lists keep the comparisons, and the bound on their length trades the time per row
for the time to compile them.

A constant enters the table only when `=` with `x` compares values: integers and
dates, INT64 decimals rescaled exactly to the scale of `x`, floats in the type `=`
converts both sides to, strings by their bytes. The other items (columns, NULL,
NaN) stay comparisons ORed with the lookup, so three-valued logic, `NOT IN` and a
NULL `x` behave as before.

### 4.12 LIKE patterns

Simple constant patterns compile to equality, prefix, suffix or substring
checks. The general matcher resumes after the most recent `%` when a
match fails. When the next pattern byte is a literal, it searches for
that byte with `memchr`, skipping positions where the match cannot resume.
An underscore can consume any byte, so the matcher tries each position
when an underscore follows the `%`.

### 4.13 Branch-free filter predicates

A filter kernel expands each top-level conjunct of its predicate on its own;
conjuncts that share a node, like the two halves of BETWEEN, become one. A
row passes when every conjunct is TRUE, so the AND between them needs no
three-valued logic: a conjunct over nullable values counts only when it is TRUE.

A conjunct is computed eagerly only when that cannot change what the query
observes: it reads only fixed-width columns and cannot fail on any input, NULL
included. Its operators and calls must be on the whitelists of total operators
and total runtime functions: comparisons, `AND`, `OR`, `NOT`, wrapping `+ - *`,
`/` and `%` by a literal other than 0 and -1, casts into a float, a bool, a 64-
or 128-bit integer or a Nullable of one, and runtime functions that cannot fail,
such as `IS NULL` and the unchecked decimal rescaling. Only cheap functions
qualify, because an eager conjunct runs for every row: the binary search of a
long constant `IN` list stays lazy. The eager conjuncts are computed for every
row the input selects, with their `AND` and `OR` as bitwise operations, and
combined into the row's mask byte with a bitwise AND. The loop then has no branches and vectorizes. With short-circuit
evaluation, a column that only a later conjunct reads is loaded behind a branch,
and the compiler cannot move a conditional load before it. The early loads are
safe: a fixed-width column is readable at every row, also at a NULL.

Any other conjunct keeps its short-circuit position after the mask, in query
order, and runs only for the rows the eager conjuncts keep. Examples are an
integer `abs` (it overflows), a checked decimal conversion, a cast through the
cast table, and a division by a column. A conjunct over strings is lazy too,
because of its byte loads rather than any risk of failing.

```sql
WHERE a < 0.7 AND b * c < 0.7 AND n % 10 <> 0   -- one vector loop
WHERE v > -10 AND abs(v) < 10                   -- abs(v) only where v > -10
```

### 4.14 Radix sort of string keys

A sort, a top-sort and a window order their row ids one key at a time, the last
key first, each with a stable radix sort. A fixed-width key is one integer per row,
sorted a byte per pass; a pass is skipped when every key has the same byte there.
A string key is sorted most significant chunk first (MSD radix sort; McIlroy,
Bostic and McIlroy, "Engineering Radix Sort", Computing Systems 6(1), 1993,
[pdf](https://static.usenix.org/publications/compsystems/1993/win_mcilroy.pdf)).
The key of a row is an integer of 7 string bytes, zero-padded, and then the count
of bytes left, clipped to 8. A string that ends in the chunk orders before the
longer strings that share its bytes, so the order stays the byte order of SQL
strings, and equal keys with fewer than 8 bytes left are equal strings. Only the
rows that tie with 8 bytes left are sorted again, on their next chunk; a tie of
at most 32 rows is sorted by insertion, comparing bytes from that chunk on. Values
with a long common prefix, such as `customer1`, `customer2`, cost a radix sort
per 7 shared bytes instead of a comparison sort of all the rows that share them.

## 5. Helpers that are not optimizations

- `TConstEvaluator` is a helper, not a pipeline pass. UNION ALL pushdown uses it
  after substituting closed projections to decide whether a branch is dead,
  needs the filter, or trivially satisfies it. `EstimateStats` uses it for
  constant comparison bounds. An expression it cannot type or evaluate is
  left as it is, so evaluating never fails a query. It evaluates through the
  Qumir VM, as the kernels compute: an expression over Qumir's own types, such
  as integer arithmetic on a date literal already folded to a number, is
  compiled alone, while one that uses a qdb type, function or operator is
  compiled with the whole qumirdb module, whose composition costs far more than
  a small expression. The planner creates one evaluator
  per query and passes it to these passes; the evaluator owns the VM frontends
  it compiles in and evaluates each constant once.
- `AssignSourceAliases`, `QualifyColumns`, `AnnotateTypes`,
  `unbound_vars`, `typing` — normalization and checking.
- `CoerceStringLiterals` runs once after the first `AnnotateTypes`. The parser
  types a quoted literal as VARCHAR; PostgreSQL gives it the type of the operand
  it is compared with. A literal compared with a DATE, an IN-list item of a
  DATE, or a literal cast to DATE becomes its DATE constant, as `DATE '...'`
  does in the parser. Estimates and pruning then see a constant bound, and
  kernels do not parse the string on every row. An invalid date is a planning
  error, as in PostgreSQL.
- `AlignSetOpBranches` runs next, before any condition moves. A `UNION ALL` takes
  its column names from its first branch and its types from all of them: INTEGER
  with BIGINT is BIGINT, and an untyped `NULL` has the type of the other branches.
  The pass writes these names and the casts into the projection of every branch.
  Here `t.i` is an INTEGER and `u.b` a BIGINT, both NOT NULL; without the cast the
  product would wrap in the first branch:

  ```sql
  SELECT count(*) FROM (SELECT t.i AS x FROM t UNION ALL SELECT u.b AS y FROM u)
  WHERE x * 1000000000 > 2500000000;
  ```

  ```
  before                                     after this pass and PushDownPredicates
  filter (> (* x 1000000000) 2500000000)     union-all
  └─ union-all                               ├─ project (x)
     ├─ project (x)                          │  └─ filter (> (* (cast |t.i| i64) 1000000000) 2500000000)
     │  └─ source t AS t                     │     └─ source t AS t
     └─ project (y)                          └─ project (x)
        └─ source u AS u                        └─ filter (> (* |u.b| 1000000000) 2500000000)
                                                   └─ source u AS u
  ```

  The pass runs again near the end of the pipeline and adds the rest of the layout,
  `Nullable`: until then, outer joins that become inner change which columns can be
  NULL. A cast between a condition and its column also hides the column from
  row-group pruning, so the first run adds only the casts that conditions need.
- `EstimateStats` — produces the row counts, distinct-value counts and
  selectivities that join ordering, CTE reuse, runtime filters and lowering
  consume. Parquet files may carry the number of distinct values (NDV) and
  equi-depth histograms in a custom footer key.

### Rows of an operator

Every operator has a rule, so that an operator in the middle of a plan does not
take the estimates of everything above it; one without a rule is a planning
error. The estimates are recomputed after a rewrite and never carried over.

A column takes its values from a *set*, the values of a column of a table. Three things
change the set: a condition on the column itself cuts it, an equality of join keys
leaves the values that both sets have, and a `UNION ALL` is a relation of its own, with
the values that the rows of its branches hold. Everything else selects rows, which then
hold fewer values of the same set: a condition on another column, a join, a grouping, a
limit. This is our own rule. It says to which numbers the containment and independence
assumptions of [Join cardinality](#join-cardinality) apply.

So a column has two counts of distinct values. The *domain* is the number of values
in its set, which min/max and the histogram describe too. An equi-join and a
comparison with a constant divide by it. The *distinct count*, at most the domain, is
the number of values left in the rows, from which the groups of a key are estimated.
A filter lowers it only for the columns whose values it bounds, so for the others it
can be more than the rows.

A range, named by a filter or shared by two join keys, cuts a set by its histogram. A
bucket with equal ends holds one value, and the others share the rest of the set
equally. So when most rows hold one default value, the rest of the range has few rows
and nearly all values. Neither a part of a column of integers nor what is outside of it
holds more values than integers. Every value has a row, so the rows of a unique column
lie where its values do, and a join with a whole dimension keeps the rows of the fact.
A histogram does not resolve one value, so a part of the range has at least the rows of
one. The histogram counts the rows of the table, so a group key keeps only min and max.

A column also keeps its *origins*: the relations that it was read from, each a table,
a CTE or a `UNION ALL`, with their rows and its two counts there. Keys that a join
equates have the origins of both.

| Operator | Rows | Domain | Distinct count |
|---|---|---|---|
| scan | the table's | the NDV of the table | the domain |
| filter | [the fraction the predicate keeps](#filter-selectivity) | the input's, at most [the values the predicate allows](#group-count) | the input's, at most the new domain |
| project | the input's | the input's for a plain reference, else none | the same as for the domain |
| join | [Join cardinality](#join-cardinality) | the input's; a key of an inner or semi join has the smaller set of its pair | the input's, at most the rows; a key has at most the smaller count of its pair |
| aggregate | [Group count](#group-count) | the input's for a key; an aggregate has none | the input's, at most the rows |
| `UNION ALL` | the sum of the branches | the distinct counts of the branches, each at most its rows | the domain |
| HOP | the input's, times size / slide | the input's | the input's |
| sort | the input's | the input's | the input's |
| top-sort | the input's, at most its limit, which counts the rows of the offset too | the input's | the input's, at most the rows |
| limit | the input's, at most the limit | the input's | the input's, at most the rows |
| skip | the input's less the skipped ones | the input's | the input's, at most the rows |
| window | the input's; with a [bound K on the rank](#211-applywindowtopk), partitions × (K − 1 + t), t rows in a group of peers | the input's; a computed column has none | the input's, with a bound at most the rows |
| inlined CTE | the definition's | the definition's | the definition's |
| reference to a spool | those of the plan the spool runs | the same plan's | the same plan's |
| late materialization | the input's | the input's | the input's |
| one row (`SELECT` without `FROM`) | 1 | none | none |

At most K − 1 rows of a partition rank before the last group of peers, which a
bound on `rank` keeps whole. So t is 1 for `row_number` and, for `rank`, the
input's rows over the groups of the partition and order keys together. An order
key without an NDV counts as one value; when none has an NDV, all rows of a
partition are peers and nothing is bounded.

An estimate is at least one row, and no estimate means unknown. A table without
statistics, such as a stream, has none, and neither has any operator that reads
one. Each decision then keeps its shape for an unknown input, such as a
symmetric join.

### Filter selectivity

A filter keeps the input rows for which its predicate is TRUE. `EstimateStats`
estimates that fraction from the statistics of the filter's input: row count,
min/max, null count, domain (NDV below), and an equi-depth histogram, as introduced by
Piatetsky-Shapiro and Connell in [Accurate Estimation of the Number of Tuples
Satisfying a Condition (SIGMOD 1984)](https://doi.org/10.1145/602259.602294).
The assumptions are those of System R, Selinger et al. in [Access Path Selection
in a Relational Database Management System (SIGMOD 1979)](https://doi.org/10.1145/582095.582099):
predicates on different columns are independent, values are uniform within a
bucket, and a predicate the statistics cannot answer gets a default, 0.5 here.

- A comparison of a column with a constant reads the histogram. The constant
  may be a closed expression such as `date '1995-01-01' + interval '1' year`;
  it is folded to a number once per query, and the plan keeps the expression.
  `<` and `>=` count the rows strictly below the constant, so a heavy value
  that repeats as a bucket boundary falls on the correct side.
- The bounds on one column form one range rather than two independent
  predicates, whose product can be far from the narrow range they describe.
  The histogram cannot resolve a range narrower than a bucket, so a range that
  can hold a value of the column keeps at least `1/NDV`, but never more than
  either bound alone: adding a conjunct never raises an estimate. A range that
  is empty or lies outside min/max keeps nothing.
- `col = c` is `1/NDV`, or nothing when `c` lies outside min/max. `col IN (...)`
  counts the distinct non-NULL constants inside min/max. `NOT IN` is estimated
  as the chain of `<>` it stands for, `(1 - 1/NDV)` per constant, so it cannot
  reach zero from a list longer than the NDV.
- Equalities with constants and IN lists allow a column a set of values. An OR
  of them on one column is the union of the sets, counted as one IN list:
  `d_year = 2001 OR d_year = 2002` is two values. Conjuncts on one column
  intersect their sets, a range on the column keeps the values inside it, and
  `<>` or `NOT IN` takes its values out, so a column constrained twice is not
  counted twice: `x IN (1, 2, 3) AND x <> 2` is two values. With a NULL among
  them, `NOT IN` is never TRUE and leaves none.
- Other disjuncts are taken as independent: `a OR b` drops the rows that both
  drop, so it keeps `1 - (1 - s_a)(1 - s_b) = s_a + s_b - s_a * s_b`, the OR
  selectivity of Selinger et al. (cited above).
- A NULL compares as UNKNOWN, so a comparison, `=`, `<>`, a range or an `IN`
  list, keeps only non-NULL rows. The NDV and the histogram describe the
  non-NULL values, and the share of them a comparison keeps is scaled by the
  column's non-NULL fraction where the null count describes the rows, as for
  `IS NULL` below.
- `col IS NULL` is the null fraction of the column, used only directly above
  the scan: the null count describes the table and is not rescaled by the
  operators in between.
- `NOT p` keeps the rows where `p` is FALSE. That is the complement of TRUE only
  when `p` cannot be NULL; otherwise the UNKNOWN rows are not known, and
  `NOT p` gets the default.
- `x = y` for two columns is 1 over the larger of their NDVs, the rule of Selinger
  et al. (cited above) that a join key pair follows too. `x <> y` is the rest.
- `x < y` for two columns takes them as independent. The fraction is the mean,
  over the rows of `y`, of the fraction of `x` below them: each equi-depth
  bucket of `y` holds an equal share of its rows and contributes the mean of
  `x`'s histogram at its two boundaries.

### Join cardinality

An equi-join is estimated from each input's row count and the domain, min/max and
histogram of its key. Selinger et al. (cited above) divide the cross product
by the larger domain of the two keys. That division rests on the containment
assumption, which Swami and Schiefer state and analyze in [On the Estimation
of Join Result Sizes (EDBT 1994)](https://doi.org/10.1007/3-540-57818-8_58):
every value of the key with fewer distinct values occurs in the other key, so
each of its rows meets `rows / domain` rows of the other side. The divisor is the
domain, not the distinct count of the rows: a filter, a join or a grouping below
selects some of the values, and the other side does not know which. Otherwise a
filtered dimension that keeps more keys than the fact references would look like a
join that keeps every fact row, and two groupings of different orders by customer
would seem to have the same customers.

When the other key has no statistics, nothing tells which values of a cut set it holds,
so the divisor is the whole set.

Two references to one CTE do have the same values. The origins show it: the keys were
read from one column of the CTE, and the part of the set that the CTE holds is the set
of both. An inlined CTE has no references, and its copies are joined like any two inputs.

The two keys rarely span the same values. A TPC-DS sales table references five
years of a date dimension that spans two centuries. Only keys inside the range
both sides span can match. Histograms of two join keys estimate the join from
the parts of the histograms that cover the same values; Ioannidis and
Christodoulakis analyze such estimates in [On the Propagation of Errors in the
Size of Join Results (SIGMOD 1991)](https://doi.org/10.1145/115790.115835).
QDB aligns the two keys on one part, the intersection of their min/max ranges,
and [cuts each side's set](#rows-of-an-operator) to it:

```text
rows = rows_L(inside) * rows_R(inside) / max(domain_L(inside), domain_R(inside))
```

Per-column statistics do not say where a filter's rows fall: `d_year = 2000`
is correlated with the date key, `d_moy = 12` is not. An unfiltered input
has inside the rows that its histogram counts there. A filtered input has
fewer keys, and two assumptions place them. Independence of the filter and
the key, the assumption of Selinger et al. carried across the filter, spreads
them over the input's whole range like the unfiltered ones. Containment
carried across the filter places them inside the intersection as far as it
holds them. QDB takes containment, because a query filters a dimension for
the rows it joins: spread over two centuries, the dates a filter keeps would
mostly fall outside the few years the fact references, and the estimate would
be the independence estimate again.
In TPC-DS SF10, `d_year = 2000` keeps 363 of 73,049 dates and `store_sales`
references 1,823 of them, so the join keeps about 363/1,823 of `store_sales`:
5.7M rows against 5.5M actual, where independence gives 143K. The trade-off is
a filter independent of the key that keeps more keys than the intersection
holds: `d_moy = 12` alone is estimated to keep every date the fact references.
That over-estimate is the safer error for a hash join that builds the smaller
estimated input: over-estimating a side can only make it build the other side,
whose estimate is no larger, while an under-estimate makes it build an input
far larger than estimated.

Containment holds for the ranges of the tables. A condition on the key of the other side
is taken as independent of the filter, like conditions on two columns of a table: a
range that holds half of the parts leaves half of the rows of one day of `lineitem`.

When the ranges coincide, as for most dimension keys, the estimate is the
one of Selinger et al. Without a histogram, min/max only bound a column and the
estimate makes no claim beyond an empty intersection.

A semi join keeps the rows whose key the other side holds. The other side holds its
distinct count of the domain's values, and that is the share of the rows inside the
intersection which stay. An anti join keeps the rest.

Containment does not hold for an anti join, which looks for rows without a match. A
filter of either side is taken as independent of its key there, and the kept keys are
spread over the whole range of their table. In TPC-DS SF100, `d_moy = 12` keeps 6,087
of 73,049 dates, a twelfth of the dates in any range. Placed among the 1,823 dates of
the sales, they would cover all of them. The birth countries of the customers who
bought outside December:

```text
containment
join inner [c_customer_sk = ss_customer_sk] build=right (rows≈1)
├─ source customer (rows≈2000000)
└─ join left_anti [ss_sold_date_sk = d_date_sk] build=right (rows≈1)
   ├─ source store_sales (rows≈287997024)
   └─ filter (d_moy = 12) (rows≈6087)

independence
join inner [c_customer_sk = ss_customer_sk] build=left (rows≈263998914)
├─ source customer (rows≈2000000)
└─ join left_anti [ss_sold_date_sk = d_date_sk] build=right (rows≈263998914)
   ├─ source store_sales (rows≈287997024)
   └─ filter (d_moy = 12) (rows≈6087)
```

The anti join has 241,443,102 rows, so the hash table belongs on `customer`. The
trade-off is a filter that does select the dates of the sales: with `d_year BETWEEN
1990 AND 2010` only the sales without a date are left, 5% of them, and the estimate
is 90%.

The matched rows hold values of both sets, so the keys of an inner or semi join take
the smaller set, with its min/max and histogram. An input that the join preserves
([Preserved inputs](predicate_pushdown.md#preserved-inputs)) also returns its
unmatched rows and keeps the set of its key; for an anti join, which drops the
matched values, it is an upper bound.

A key of several pairs multiplies the domains of its columns. That is right for
separate keys, but the columns of a composite key are correlated: TPC-H
`(ps_partkey, ps_suppkey)` has 8M combinations, not 2M × 100K. So the pairs whose
origins have the same two relations are taken as one foreign key: every row of the
referencing relation has its match in the referenced one, which has no more keys than
rows. A condition on one side only selects rows, whose keys are still looked up among
all 8M. Conditions on a column on both sides leave `a * b / c` of the keys, where a and b
are the parts of its values that they keep and c the common part: 80K keys for the same
1% of the parts on both sides. The join is then estimated on this one key and on the
other pairs, as a join of a join can have. The range of a composite key comes from a
condition, not from the tables, so its rows inside are those that the histograms count,
without containment.

The direction is read from the statistics of the two relations. A referencing key
holds a subset of the referenced key's values, so its domains are no larger on any
pair, and smaller on some. `store_returns` references `store_sales` on
`(item, ticket)` with 1.7M tickets against 2.4M, though it has a tenth of the
rows. When the domains agree, as for `lineitem` and `partsupp`, the smaller relation is
taken as the referenced one, which can over-estimate but not under-estimate.

A pair can compare a column with a computed one: TPC-H q2 joins `partsupp` with the
lowest `ps_supplycost` of each part. The pair belongs to the same key, and the rows of
the relation that has all columns, here `partsupp`, bound it.

A key column has the origins of every column that the joins below equate with it,
whichever of them `ExtractEquiJoins` chose as the key.

A join's residual, the part of its condition other than key equalities, keeps
the share of the key matches it accepts. It is estimated by the filter rules
over the joined row and taken as independent of the keys. In TPC-DS SF10,
`inv_quantity_on_hand < cs_quantity` keeps about 5% of the `catalog_sales ⋈
inventory` matches on the item key, read from the two quantity histograms. A
semi or anti join keeps a row whose key matches include one the residual
accepts: with its matches taken as independent, a row with `m` matches loses
them all with probability `(1 - s)^m`.

A residual OR whose every branch constrains an input gives that input a
necessary condition, which predicate pushdown applies below the join
([predicate_pushdown.md](predicate_pushdown.md)). The join's rows then already
satisfy those side filters `D`. The residual `R` implies them, so over those
rows it keeps `P(R | D) = P(R) / P(D)` of the matches, not `P(R)` once more,
which would count the conditions of each branch twice. In TPC-DS q48,
`store_sales ⋈ customer_demographics` with its OR residual is estimated at
138K rows against 123K actual. Join ordering estimates its joins before pushdown
derives the side filters, so the residual keeps `P(R)` there and the two estimates
agree.

The estimates decide the join order. Customers who ordered both early and late:

```sql
WITH early AS (SELECT o_custkey AS k, count(*) AS n FROM orders
               WHERE o_orderdate < DATE '1992-02-01' GROUP BY 1),
     late AS (SELECT o_custkey AS k, count(*) AS n FROM orders
              WHERE o_orderdate >= DATE '1998-07-01' GROUP BY 1)
SELECT c_name, early.n, late.n
FROM early JOIN late ON early.k = late.k JOIN customer ON c_custkey = early.k
WHERE c_mktsegment = 'BUILDING';
```

```
the groups as the domain                      the values of o_custkey as the domain
join [c_custkey = late.k]     rows≈3,840      join [c_custkey = early.k]    rows≈767
├─ join [c_custkey = early.k] rows≈3,840      ├─ filter (customer)          rows≈30,000
│  ├─ filter (customer)       rows≈30,000     └─ join [late.k = early.k]    rows≈3,839
│  └─ early                   rows≈19,200        ├─ late                    rows≈19,999
└─ late                       rows≈19,999        └─ early                   rows≈19,200
```

On the left the groups of one side are taken to be among those of the other, 19,200
customers in both. On the right they are two selections from 100,000 customers, and
`early ⋈ late` comes first. In TPC-H SF1 it has 3,579 rows, and the query returns 777.

### Group count

An aggregate has a group for each combination of values its keys hold. With the
keys taken as independent, as Selinger et al. (cited above) take predicates,
that is the product of their distinct counts. The keys of one table are rarely
independent: the names, cities and numbers of the customers have no more combinations
than there are customers, while their NDVs multiply to far more. A bound corrects
this without statistics on column groups. The rows of an operator hold at most
one combination each, and the operators above it drop, repeat and combine these
rows, which adds no combination of its columns.

`EstimateGroups` counts the combinations down the plan, from the input of the
aggregate to the tables and the references to CTEs. An operator holds at most
the combinations that its inputs hold and at most as many as its estimated rows.
A key has the smallest distinct count found on the way down.

- A join multiplies the counts of its two sides, each over the keys that come
  from it. The keys of one table thus count at most the rows its filters leave,
  and the two copies of a table in a self-join count separately.
- Columns that an inner join equates are one key, counted on the side with fewer
  rows. The rows of the other side then do not bound it together with the other
  keys of that side, which can only raise the estimate.
- `UNION ALL` adds the counts of its branches. An aggregate passes on the keys
  it groups by, so its own groups bound the ones above it.

```sql
SELECT c.name, c.city, count(*)
FROM sales s JOIN customer c ON s.customer_id = c.id
WHERE c.country = 'NL'
GROUP BY c.name, c.city;
-- NDV(name) * NDV(city) = 90,000 * 5,000; customer keeps 1,000 rows: 1,000 groups
```

A filter cuts the set of its own column: `col = c` leaves one value, an `IN` list as
many as it has constants, a range [the values between its ends](#rows-of-an-operator),
an OR the sum of its branches if each bounds the column.
A condition repeated higher up, as by the consumers of a CTE, leaves the same values.

A key without an NDV, such as an expression, is guessed to have 100 values. The
guess orders joins and sizes hash tables. The choice of a
[partial aggregate](aggregation.md#partial-aggregate-plan) asks for evidence
instead, the count of the keys that have an NDV, to which other keys can only
add. An NDV does not count NULL, so the estimate leaves out the group of NULL
keys, which an outer join can add.
