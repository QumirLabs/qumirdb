# Subquery decorrelation

Subqueries are removed at **build time**, before the optimizer passes, so the
resulting joins flow through [join_reorder.md](join_reorder.md) and
[predicate_pushdown.md](predicate_pushdown.md) like any other.

## Local and outer references

Rewrites that need a subquery's correlation - a scalar subquery, an `IN` nested in
a boolean expression, a disjunction of `EXISTS` - resolve each identifier in the
subquery's `WHERE` against the subquery's own `FROM` first, as SQL scoping does. A
qualified reference is local when its qualifier names a `FROM` item. A bare
reference is local when a `FROM` item - a table, a CTE or a derived table - has a
column of that name, so an inner column shadows an outer one. Every other
reference is outer. Table names resolve as in the plan itself: the subquery's own
CTEs shadow those of enclosing queries and the base tables. The columns of every
`FROM` item are known before the subquery is built, from the table schema or the
select list of a CTE or derived table, so no reference is left unclassified.

## EXISTS / IN → semi / anti join

A top-level `WHERE` conjunct that is `EXISTS`/`IN` (or its negation) wraps the
current node:

| Conjunct | Join |
|---|---|
| `EXISTS (sub)` | `LEFT SEMI` |
| `NOT EXISTS (sub)` | `LEFT ANTI` |
| `x IN (sub)` | `LEFT SEMI` on `x == <sub's one column>` |
| `x NOT IN (sub)` | `LEFT ANTI` on `x == <sub's one column>`, NULL-aware (below) |

`EXISTS`: the subquery's `FROM` becomes the right input, its whole `WHERE`
(correlation + local predicates) becomes the join residual. Equijoin later lifts
the correlation equalities into keys and pushes the rest.

```
... AND EXISTS (SELECT * FROM l2 WHERE l2.l_orderkey=l1.l_orderkey
                                   AND l2.l_suppkey<>l1.l_suppkey)
=>
join left_semi  residual (&& (== l2.l_orderkey l1.l_orderkey)
                             (!= l2.l_suppkey  l1.l_suppkey))
├─ <outer>
└─ source l2
=> after equijoin: key [l1.l_orderkey = l2.l_orderkey], residual (!= ...)
```

`IN`: the subquery is built as a full plan (must project exactly one column) and
the residual is `operand == <that column>`.

`NOT IN` is three-valued: TRUE for an empty list; otherwise FALSE when `x`
matches a list value, NULL when `x` or a list value is NULL, and TRUE else. The
anti join decides only the matches and keeps the NULL rows that `WHERE` drops. When
the operand or the list column is nullable, the list is therefore shared by two
references, like a CTE referenced twice. A global aggregate over the second one
counts its rows `n` and non-NULL values `v`, a keyless join above the anti join
brings that one row to its output, and a filter there keeps
`n = 0 OR (x IS NOT NULL AND n = v)`. The anti join's input stays the `FROM`
tree, so it still sinks below inner joins. With both sides non-nullable `NOT IN`
is never NULL and the plain anti join is exact.

An uncorrelated `IN` inside an expression (under `OR` or `NOT`, in the SELECT
list or `HAVING`) cannot drop rows. It becomes a mark join: a LEFT join of the
outer input to the `DISTINCT` list on the `IN` key, whose null-extended column is
the marker. `marker IS NOT NULL` is TRUE exactly where `IN` is TRUE, which is all
that matters under `AND` and `OR` in `WHERE` or `HAVING` and in a `CASE WHEN`
condition. In any other place, when a NULL is possible, the same counts give the
rest: FALSE where they decide a miss and NULL otherwise, so `NOT (x IN (sub))` and
a SELECT-list value see the three-valued `IN`.

## Scalar subqueries

`ExtractScalarSubqueries` walks a predicate; each scalar `TSubqueryExpr` is
replaced by a reference to a fresh column, and the subquery is attached to the
node. Two cases.

### Uncorrelated → broadcast join

The subquery is evaluated once, and a keyless join appends its value to every
outer row. Its single output column is renamed `__scalar_N__`. A subquery that
returns no row has the value NULL, so the join is a `LEFT` join in general: with
an empty right side the outer rows survive with `__scalar_N__` NULL
([join.md](join.md#joins-without-equi-keys)):

```
SELECT id, (SELECT x FROM u WHERE x > 100) AS m FROM t
=>
project (id, m)                            # m is NULL for every row
└─ join left
   ├─ source t
   └─ project (__scalar_0__)
      └─ filter (> u.x 100)
         └─ source u
```

A filter keeps a row only when its predicate is TRUE. When a `WHERE` or
`HAVING` conjunct compares a column with the subquery value, a NULL value makes
the conjunct NULL and drops the row anyway. Outer-join simplification
([optimizations.md](optimizations.md)) then turns the join into an `inner`
one, which join reordering can move and equi-join extraction can key (q6 and
q15 compare a column with the subquery):

```
... AND c_acctbal > (SELECT avg(c_acctbal) FROM customer WHERE c_acctbal>0)
=>
filter (> c_acctbal __scalar_0__)
└─ join inner                              # 1-row right side
   ├─ <outer>
   └─ project (__scalar_0__ = avg…)        # global aggregate, one row
```

Used by q11 (HAVING), q15, q22. Under `IS NULL`, `CASE` or `coalesce`, in an
`OR` whose other branch does not reject the NULL, and in the SELECT list, the
join stays `LEFT`. The same rule applies to the LEFT join of a correlated
subquery below.

SQL gives a scalar subquery a value only when it returns at most one row, so
its relation is marked as yielding at most one row, and the estimates take that
as a bound. In TPC-DS q6, `(SELECT DISTINCT d_month_seq FROM date_dim WHERE
d_year = 2000 AND d_moy = 2)` is one row; its aggregate alone would be estimated
at the 30 dates of that month, and the dates equal to it at 912 instead of 29.

### Correlated → LEFT join on the correlation columns (Apply elimination)

A correlated scalar subquery references outer columns. It is decorrelated by
returning its correlation columns and `LEFT JOIN`-ing it back on them; an
aggregating subquery is also grouped by them. The correlation columns identify
the outer row each subquery row belongs to.

Detection: a `WHERE` equality between one **local** and one **outer** ident (see
[Local and outer references](#local-and-outer-references)) is a correlation pair
`(outerCol, localCol)` when every row passing the `WHERE` satisfies it: it is a
conjunct, or every branch of an `OR` requires it, as in
`(a = out AND P1) OR (a = out AND P2)`. The rest stay as the subquery's local
filter. An equality inside only some branches of an `OR`, or under `NOT`, holds
just for some rows: as a group and join key it would drop the rows of the other
branches, so such a subquery is rejected with an error until general unnesting
handles it. The same rule picks the correlation of each `EXISTS` in a disjunction
of `EXISTS`.

Rewrite of the subquery:
- `GROUP BY` each `localCol` when the subquery aggregates (an aggregate, GROUP
  BY or HAVING), or when it is a `SELECT DISTINCT` of constants and correlation
  columns, which that grouping computes; a plain subquery keeps its rows;
- prepend `localCol AS __corr_N_k__` to its SELECT (a fresh, unambiguous name);
- `WHERE` keeps the local predicates; each correlation equality is renamed
  to `localCol = localCol`.

Then `LEFT JOIN` the outer node with the rewritten subquery on
`outerCol == __corr_N_k__`, and rename the original single output to
`__scalar_N__`.

```
SELECT sum(l_extendedprice)/7.0 FROM lineitem, part
WHERE p_partkey=l_partkey AND p_brand=B AND p_container=C
  AND l_quantity < (SELECT 0.2*avg(l_quantity) FROM lineitem
                    WHERE l_partkey = p_partkey)        -- correlated on p_partkey
=>
filter (< l_quantity __scalar_0__)
└─ join left [p_partkey = __corr_0_0__]
   ├─ <lineitem × part with the other WHERE conjuncts>
   └─ project (__corr_0_0__, __scalar_0__)
      └─ aggregate keys=[__corr_0_0__] aggs=[__scalar_0__ = 0.2*avg(l_quantity)]
         └─ source lineitem            -- group by l_partkey, exposed as __corr_0_0__
```

`LEFT` keeps the outer rows wherever the subquery appears: a part with no
matching lineitems yields `NULL` for SUM, MIN, and AVG. Here `l_quantity < NULL`
is unknown and the row is filtered out, matching SQL scalar semantics, so
outer-join simplification later makes the join inner (see below). The comparison
spans both sides and stays above the join or in its residual.

An ungrouped COUNT has a different identity: no matches mean zero. Its aggregate
states pass through the LEFT join, COUNT states recover zero, and the scalar
expression is evaluated afterward. This order also makes `COUNT(*) + 1` yield
one for an empty input without changing a NULL produced by the scalar expression
on an existing group.

HAVING is evaluated after these identities are restored. If it rejects the
aggregate row, the scalar subquery yields NULL. Explicit GROUP BY retains its
ordinary missing-group behavior; it does not acquire an empty identity group.

`ORDER BY`, `LIMIT` and `OFFSET` choose rows for one outer row, so they apply
to each group of equal correlation columns, not to the whole result. They become
a `row_number()` window partitioned by the correlation columns and ordered by the
`ORDER BY` keys, and a filter `OFFSET < row_number <= OFFSET + LIMIT`:

```
SELECT t.id, (SELECT s.v FROM s WHERE s.k = t.id ORDER BY s.v LIMIT 1) FROM t
=>
join left [t.id = __corr_0_0__]
├─ source t
└─ project (__corr_0_0__, __scalar_0__)
   └─ filter (<= __row_number_0 1)
      └─ window partition=[__corr_0_0__] order=[v asc] fns=[__row_number_0=row_number]
         └─ project (__corr_0_0__, v)
            └─ source s
```

Without `LIMIT` the order does not change the value and is dropped. An ungrouped
aggregate has exactly one row per outer row, so it needs no window: `LIMIT 0` or
a positive `OFFSET` makes the subquery empty and its value NULL, COUNT included,
and any other `LIMIT` keeps the row.

Multiple correlation columns are supported (one join key each, and one group
key each in a grouped subquery).
The correlated subquery may itself sit inside an `IN` subquery — it is handled
recursively while that `IN`'s body is built (q20: correlation on `ps_partkey` and
`ps_suppkey`).

### Interaction with the optimizer

When the WHERE comparison with `__scalar_N__` rejects its NULL, the usual case,
outer-join simplification makes the decorrelation join inner before join
ordering. The aggregated subquery is then one more relation of the inner region,
and the comparison becomes a key of the join that brings it in when it is an
equality (TPC-H q2), or its residual otherwise (q17, q20). A decorrelation join
that stays LEFT separates the outer WHERE filter from the inner FROM chain.
Reorder threads the filter's equalities **through** the LEFT join so the inner
chain still reorders connectedly, as in the q72 example in
[join_reorder.md](join_reorder.md).

The renamed equality `localCol = localCol` only rejects NULL keys, which the
join would not match anyway. `SimplifySelfEquality` drops it for a non-nullable
column and turns it into `localCol IS NOT NULL` for a nullable one before
statistics are estimated, so it is not costed as a selective predicate
([optimizations.md](optimizations.md)).

## Limits

- correlation is detected only from equalities (`localCol == outerCol`) that the
  whole predicate requires;
- the correlated subquery must reduce to a single value (one non-correlation
  output column);
- more than one row per outer row is not detected at run time, so a subquery
  that may return several needs `LIMIT 0` or `LIMIT 1`; an ungrouped aggregate
  and a `DISTINCT` of constants and correlation columns return at most one, and
  a grouped subquery without `LIMIT` is not checked yet;
- window functions of a correlated subquery are not partitioned by the
  correlation columns; a plain subquery with one is rejected;
- `WITH RECURSIVE` in scalar subqueries is not handled.
