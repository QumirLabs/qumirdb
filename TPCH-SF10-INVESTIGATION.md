# TPC-H SF10 execution gap: QumirDB and DuckDB

On the same SQL and Parquet files, QDB spent **21.983 s** executing the 22
queries and DuckDB spent **15.984 s**. These totals sum the median of three
trials per query. QDB was slower in all three trials on 18 queries. Q4 explains
0.388 s of the 5.999 s gap. The largest gaps were Q5 and Q13.

## Measurement

The original runs recorded 19.837 s of QDB execution and 12.45 s of DuckDB
process wall time. The original DuckDB runner used `/usr/bin/time -p`. It also
used different SQL parameters on some queries, such as the Q9 color, Q13
comment pattern, and Q18 quantity threshold.

The controlled comparison used the exact SQL files from the original QDB
run and the same `/tmp/tpch/pq10` data. It ran in the Linux sandbox on WSL2
with those Parquet files on tmpfs, with 12 scheduler workers for QDB and
`threads=12` for DuckDB. The QDB baseline was a local `RelWithDebInfo` build
from the checkout at `ae7d6e35`. Its binary SHA-256 was
`372a4c93bccf232c1b859d8554cea0cd457ae7ca8ff35a2772eba62cf3226bed`.
DuckDB was 1.5.5 (`d8cdaa33fd`). Each query and engine ran in its own
process. The runner shuffled query order and alternated which engine ran
first. Both emitted CSV. QDB used its persistent JIT cache with operator
instrumentation disabled during timing.

QDB time is the CLI's execution interval after planning, kernel generation
and JIT. DuckDB time is an estimate from detailed JSON profiling:
`latency - (planner + all_optimizers + physical_planner)`. View registration
and process startup happened outside that interval. The two timers differ in
their accounting for result delivery and profiling overhead. [QDB timer](bin/cli.cpp) ·
[DuckDB timing phases](https://github.com/duckdb/duckdb/blob/d8cdaa33fd/src/main/client_context.cpp#L364-L422)

Regenerate the QDB SQL for the same dataset layout with:

```sh
MODE=sql RENDER_ONLY=1 OUT_DIR=build/tpch-investigation/rendered \
  benchmark/tpch/run_tpch.sh /tmp/tpch 10
```

For DuckDB, create a view over `read_parquet('/tmp/tpch/pq10/<table>.parquet')`
for each TPC-H table before profiling the rendered SQL. The original local
artifacts are under `/tmp/qdb-tpch-debug`: `matched/all-runs.csv` records
individual measurements and `qdb-operator-stages.csv` records instrumented
operator counts and CPU time.

## Execution times

Times are seconds. The trial columns preserve the run order within each query.

| Query | QDB trials | DuckDB trials | QDB median | DuckDB median | Gap |
| --- | --- | --- | ---: | ---: | ---: |
| Q1 | 1.203, 1.848, 1.317 | 0.883, 0.937, 0.638 | 1.317 | 0.883 | +0.434 |
| Q2 | 0.406, 0.448, 0.332 | 0.157, 0.230, 0.172 | 0.406 | 0.172 | +0.234 |
| Q3 | 1.044, 0.982, 1.059 | 0.672, 0.809, 0.742 | 1.044 | 0.742 | +0.301 |
| Q4 | 1.015, 0.857, 0.871 | 0.532, 0.483, 0.405 | 0.871 | 0.483 | +0.388 |
| Q5 | 1.649, 1.524, 1.322 | 0.815, 0.945, 0.806 | 1.524 | 0.815 | +0.708 |
| Q6 | 0.511, 0.494, 0.456 | 0.234, 0.268, 0.255 | 0.494 | 0.255 | +0.239 |
| Q7 | 1.078, 1.252, 1.064 | 0.619, 0.845, 0.609 | 1.078 | 0.619 | +0.459 |
| Q8 | 0.763, 0.878, 0.769 | 0.775, 0.836, 0.579 | 0.769 | 0.775 | −0.006 |
| Q9 | 2.062, 1.929, 1.732 | 1.702, 1.969, 1.924 | 1.929 | 1.924 | +0.005 |
| Q10 | 1.460, 1.330, 1.589 | 1.121, 1.063, 1.014 | 1.460 | 1.063 | +0.396 |
| Q11 | 0.172, 0.244, 0.169 | 0.115, 0.148, 0.103 | 0.172 | 0.115 | +0.057 |
| Q12 | 0.841, 1.011, 0.818 | 0.529, 0.471, 0.393 | 0.841 | 0.471 | +0.370 |
| Q13 | 1.903, 2.033, 1.837 | 1.681, 1.246, 1.196 | 1.903 | 1.246 | +0.657 |
| Q14 | 0.451, 0.579, 0.464 | 0.446, 0.681, 0.421 | 0.464 | 0.446 | +0.018 |
| Q15 | 0.504, 0.628, 0.453 | 0.385, 0.421, 0.367 | 0.504 | 0.385 | +0.119 |
| Q16 | 0.309, 0.322, 0.322 | 0.272, 0.287, 0.285 | 0.322 | 0.285 | +0.037 |
| Q17 | 0.855, 0.810, 0.662 | 0.475, 0.548, 0.455 | 0.810 | 0.475 | +0.335 |
| Q18 | 1.579, 1.550, 1.525 | 1.272, 1.205, 1.267 | 1.550 | 1.267 | +0.283 |
| Q19 | 1.776, 1.360, 1.262 | 0.864, 0.995, 0.649 | 1.360 | 0.864 | +0.495 |
| Q20 | 0.579, 0.723, 0.635 | 0.404, 0.583, 0.435 | 0.635 | 0.435 | +0.199 |
| Q21 | 2.195, 2.233, 1.965 | 1.823, 1.911, 1.671 | 2.195 | 1.823 | +0.372 |
| Q22 | 0.336, 0.353, 0.303 | 0.438, 0.439, 0.412 | 0.336 | 0.438 | −0.102 |
| **Sum of medians** | | | **21.983** | **15.984** | **+5.999** |

Comparing CSV values as multisets, with numeric formatting normalized, gave
exact matches on 20 queries in all three runs. Q1 differed in the final digit
of one `AVG`. Q17 differed in the printed precision of a decimal division
(`3186135.45` versus `3186135.455714286`).

## Where the extra work comes from

- **Q5, join order.** QDB joins `lineitem` with date-filtered orders before
  restricting customers to the region. That join emits 9.11 million rows
  versus 1.82 million with the earlier region restriction in DuckDB.
- **Q13, outer join and exchange.** Both plans emit 15.34 million rows from the
  outer join. The join is the most expensive QDB stage in the operator profile.
  QDB then partially aggregates and sends 10.04 million rows through another
  hash exchange on the customer key, which already partitioned the join.
- **Q4, filter direction.** The baseline builds a left semi join on 574,000
  filtered orders. Its runtime filter rule only permits publishing from the
  right. The large `lineitem` stream sends 37.93 million rows through the
  exchange and the semi join returns 525,915 orders. In an equivalent SQL
  experiment an inner join supplies the filter from the small orders input.
  The `lineitem` exchange shrinks to 1.45 million rows and the median goes
  from 0.834 s to 0.604 s in three paired trials with identical results.
- **Q6 and Q12, scan and filtering.** QDB decodes projected columns for the
  whole scan batch and applies the row predicate in a separate operator.
  In Q6 it also computes the projection over the entire batch, even though
  just 1.14 million of 59.99 million rows pass. In Q12 DuckDB applies part of
  the predicate during decoding and emits 9.11 million rows from the scan.
  Disabling DuckDB's `filter_pushdown` raised the Q12 median from 0.361 s to
  0.750 s in a separate three-trial comparison.
  [DuckDB's Parquet scan](https://github.com/duckdb/duckdb/blob/d8cdaa33fd/extension/parquet/parquet_reader.cpp#L1444-L1474)
- **Q18, aggregation exchange.** The baseline moves 59.99 million rows
  (720 MB of logical payload) before grouping by order key. Reducing
  `aggregate:partial_min_reduction_factor` to 2 cuts this to 15.00 million
  rows (300 MB). The extra grouping work offsets that saving in three paired
  trials (1.480 s versus 1.524 s median). Disabling runtime filters made Q18
  slower, since they already cut the inputs of the later joins.

Six workers instead of 12 left a clear gap in the selected Q4, Q6, Q7 and Q12
checks. A single shuffle partition increased the median for all six tested
queries.

## Small change tested: publish semi-join filters from either side

An equi-semi join can discard a right row whose key is absent from the left
input. The optimizer now considers the left side for filter publication
using the same cost model as the right. With a left build, a possible match
from the filter still goes through the existing join kernel, which marks
matching left rows and emits each once. The change is confined to equi-semi
joins without residual predicates and uses the existing filter transport
and join kernels. [Planner rule](qdb/plan/passes/runtime_filters.cpp) ·
[Join contract](docs/arch/join.md)

Q4 was the only changed optimized plan among the 22 SF10 queries. With the
original Q4 SQL, the `lineitem` exchange fell from **37,929,348** to
**1,450,471** rows (151.7 MB to 5.8 MB of logical payload). The join emitted
525,915 orders in both profiles. The CSV results were identical in all
seven timed pairs.

Each binary ran once to warm up. Both used the same build configuration,
SQL, 12 workers, CSV sink and JIT cache. The run order alternated within
each pair. Operator instrumentation ran separately from the timed trials.

| Pair | Baseline execution (s) | Left filter execution (s) |
| --- | ---: | ---: |
| 1 | 0.850 | 0.538 |
| 2 | 0.785 | 0.550 |
| 3 | 0.782 | 0.498 |
| 4 | 0.839 | 0.672 |
| 5 | 0.773 | 0.597 |
| 6 | 0.816 | 0.514 |
| 7 | 0.820 | 0.498 |
| **Median** | **0.816** | **0.538** |

This cuts Q4 execution time by **34%**. Median execution CPU time fell from
8.961 s to 5.792 s. The individual timings and operator logs are under
`build/tpch-investigation/`. There was no full-suite timing rerun of the
candidate.

The join tests cover filter placement, duplicate left and right keys, and
ordinary equality on nullable keys. The full native SQL regression run found
one expected plan change in TPC-DS Q95. The updated case passed with its
existing result expectation. Browser plan-export integration passed.
The browser SQL suite passed 797 cases and failed the Rust external-module
case, which also fails on the baseline because the local toolchain is
missing the standard-library sources needed to build that fixture.

## Follow-up: publish from the left build of residual joins

Q21 has a semi join and an anti join with a supplier inequality as their
residual. They already build the left side, which keeps the individual rows
and marks those with an accepted match. A right row whose order key is
absent from the left cannot set a mark in either join. The runtime filter
pass can now publish those left keys for both joins and filter their right
inputs before repartitioning. The residual still decides which pairs match.

This was the only changed optimized plan among the 22 TPC-H queries. The
two right exchanges fell from **59.99 million and 37.93 million** rows to
**3.52 million and 2.45 million**. Their combined logical payload fell from
783.3 MB to 47.8 MB. The baseline includes the Q4 improvement. The same
build configuration, SQL, 12 workers, CSV sink and JIT cache were used in
both binaries. After one warmup per binary, the order alternated within
each pair. All pairs returned identical CSV.

| Pair | Baseline execution (s) | Left filters execution (s) |
| --- | ---: | ---: |
| 1 | 1.927 | 1.442 |
| 2 | 1.951 | 1.414 |
| 3 | 2.065 | 1.506 |
| 4 | 2.023 | 1.422 |
| 5 | 1.796 | 1.386 |
| 6 | 1.972 | 1.838 |
| 7 | 1.945 | 1.630 |
| **Median** | **1.951** | **1.442** |

Q21 execution dropped by **26%**. Median execution CPU time fell from
21.518 s to 16.048 s. The paired timings and separate operator profiles are
under `build/tpch-q21-runtime-filters/`.

The native suite changed three expected plans (TPC-H Q21 and TPC-DS Q16
and Q94). Those tests passed after updating only the plan goldens. The
focused join tests cover residual rejection, nullable keys and duplicate
matches. Browser plan-export integration and the selected browser
semi-join regressions passed.

## Experiment: always honor the selection in computed projections

A native prototype passed the input mask to the existing projection kernel
on every call. In five paired trials on the same setup, Q6 went from 0.530 s
to 0.427 s median. On Q1, where about 98% of rows pass the filter, the median
rose from 1.199 s to 1.301 s. The other controls were Q12 (0.878 to 0.842 s),
Q14 (0.479 to 0.484 s), and Q19 (1.472 to 1.393 s). All pairs returned the
same CSV. The prototype was reverted. The raw trials are under
`build/tpch-project-selection/`.

An adaptive version could keep the dense loop for nearly full batches and
use the mask for sparse ones. Q6 also still decodes all its projected
Parquet columns and allocates output for the full batch. Avoiding either
of those costs is separate from skipping arithmetic on rejected rows.

## Follow-up: aggregate on the existing join partitions

In Q13 the first aggregate groups by `customer.c_custkey`, the preserved
key of the preceding left join. All rows in each of those groups are on
one join lane already. The lowerer now connects each of the six join
lanes to a complete aggregate with a one-to-one connection. The partial
aggregate and exchange that sent **10.04 million rows (120.4 MB)** to a
combine stage are gone. The second aggregate still exchanges the
1.5 million customer counts by `c_count`.

The proof applies when all the keys used to partition the join on one
eligible output side are present in the grouping. It holds across
filters. Grouping by a NULL-extended key can combine rows from several
lanes, so such a group still needs the exchange.
[Aggregation lowering](docs/arch/aggregation.md#partial-aggregate-plan)

The baseline includes the Q4 and Q21 improvements. Both binaries used
the same build configuration, Q13 SQL, 12 workers, CSV sink and JIT
cache. Each ran one warmup. The order alternated within pairs and
operator instrumentation ran separately. The CSV matched in every pair.

| Pair | Baseline execution (s) | Aggregate on join partitions (s) |
| --- | ---: | ---: |
| 1 | 1.589 | 1.586 |
| 2 | 1.572 | 1.553 |
| 3 | 1.395 | 1.377 |
| 4 | 1.686 | 1.377 |
| 5 | 1.412 | 1.469 |
| 6 | 1.717 | 1.706 |
| 7 | 1.509 | 1.433 |
| **Median** | **1.572** | **1.469** |

The two execution medians differ by **6.6%**. Execution was faster in
six of seven pairs, with a median within-pair improvement of **1.2%**.
Execution CPU time fell from a median of 14.464 s to 13.193 s, with a
median within-pair improvement of 4.0%. The outer join remains the most
expensive stage. Individual timings and profiles are under
`build/tpch-q13-local-aggregate/`.

The graph tests check the direct edge by lane, results with duplicate join
keys, and a single NULL group when grouping by the null-extended side of a
left join. Both graphs also run from their serialized specs. The native SQL
regressions and browser plan-export integration passed. Five distributed
tests needed a separate run with loopback sockets enabled and passed there.

## Q5: enumerate joins on implied equalities

The Q5 predicates equate the customer's nation with the supplier's nation
and the supplier's nation with the `nation` key. That also lets the
optimizer join `customer` directly to the nations selected by `region`.
DPccp already used this equality to estimate candidate joins and to derive
their keys. Its connectivity check only admitted joins supported by a
written predicate, excluding the early customer join. Using the same
equality classes to check connectivity lets the optimizer consider it.
[Join reordering](docs/arch/join_reorder.md)

With the early region filter, the join between `orders` and `lineitem`
emits 1.82 million rows instead of 9.11 million. Of the 22 SF10 plans,
only Q5 and Q9 changed. In Q9 the filtered parts now join to `partsupp`
and `supplier` before the plan brings in `lineitem`.

The baseline includes the preceding Q4, Q21 and Q13 improvements. Both
binaries ran the original SQL on the same SF10 Parquet data, with the same
`RelWithDebInfo` build configuration, 12 workers, CSV output and persistent
JIT cache. Each query had one warmup per binary and seven paired runs in
the sandbox, varying which binary ran first. The output matched in every
pair. Times below are CLI execution times after compilation. Operator
profiles ran separately.

| Query | Baseline median (s) | Candidate median (s) | Median within-pair improvement | Faster pairs |
| --- | ---: | ---: | ---: | ---: |
| Q5 | 1.193 | 0.741 | 37.9% | 7 of 7 |
| Q9 | 1.685 | 1.613 | 10.3% | 4 of 7 |

Q5 median execution CPU time fell from 13.282 s to 7.837 s. Median
planning time went from 6.6 ms to 6.9 ms. Q9's elapsed improvement varied
by pair, with median execution CPU time falling from 17.678 s to 16.802 s.
The comparison timed only the two queries with changed plans. Individual
runs, plans and profiles are under `build/tpch-q5-transitive-cbo/`.

## Experiment: count orders before the left join in Q13

An equivalent SQL rewrite groups the qualifying orders by customer key
and computes `COUNT(o_orderkey)` before joining to customers. The join
then attaches each count to each matching customer row. The outer
grouping sums these counts, with zero for an unmatched customer. Keeping
this grouping preserves the original result even when the customer input
contains duplicate keys. Counting the nullable order key also preserves
the original treatment of NULL order keys.

The outer join emitted 1.50 million rows instead of 15.34 million.
With the earlier exchange optimization already in the baseline, seven
paired runs on the same build and SF10 data gave:

| Q13 form | Median execution (s) | Median within-pair improvement |
| --- | ---: | ---: |
| Original SQL | 1.434 | |
| Preaggregate orders, retaining the customer grouping | 0.894 | 38.2% |
| Preaggregate orders, assuming a unique customer key | 0.836 | 41.0% |

All three forms returned identical CSV on SF10. The general rewrite also
matched the original on a small fixture with duplicate customers, NULL join
and order keys, and customers with no qualifying orders. The measured gain
comes from changing the SQL. An optimizer pass could apply the general
rewrite to the original query.
The SQL, paired runs and operator profiles are under `build/tpch-next/`.

## Q13: push grouped counts below the outer join

The optimizer now applies the preaggregation to the original Q13 SQL.
It consults statistics on the join keys and requires a fourfold estimated
reduction. The outer join attaches counts to preserved rows, the existing
customer grouping sums them, and a final projection restores zero for
groups without a match. [Optimizer rule](docs/arch/optimizations.md#211-count-before-an-outer-join)

The baseline was `ef2e87ef`. Five paired runs on the same SF10 data used
12 workers, `RelWithDebInfo` binaries, CSV output, and the persistent JIT
cache. All five pairs returned identical CSV. The median CLI execution
time was **1.571 s before and 1.098 s after**. Individual timings are in
`build/tpch-total/push-count/runs.csv`.

## SF10 experiments for a further three-second reduction

The 22-query profile at `ef2e87ef` recorded 103 summed CPU seconds in
Parquet sources, 75 in hash exchanges and 33 in runtime filters. These
are instrumented operator CPU times. In Q19 the `lineitem` scan read
59.99 million rows and emitted 2.66 GB of logical payload. Its busiest
of 12 scan lanes read 3.6% above the mean. The existing morsel queue was
enabled in every experiment.

| Experiment | Queries | Baseline total (s) | Candidate total (s) |
| --- | ---: | ---: | ---: |
| Force 12 shuffle partitions | 13 | 13.774 | 14.030 |
| Raise the shuffle byte target to 8 MiB and queue depth to 2 | 12 | 12.616 | 12.248 |
| Q13 rewrite and faster shuffle routing and copies | 22 | 18.910 | 18.178 |
| Add mmap, 64K scan batches and sparse projection to the previous prototype | 14 | 13.297 | 13.369 |

Totals sum per-query execution medians against each experiment's own
baseline. The 22-query comparison had
three paired runs per query. Each subset had two. All pairs returned
identical CSV. The shuffle prototype regressed Q17 in all three pairs.
The settings stayed at their defaults and both prototypes were removed
from the working version. Plans, profiles and individual timing files
are under `build/tpch-total/`.

### LIKE wildcard backtracking

Q13's pattern `%special%packages%` and Q16's `%Customer%Complaints%`
use the general LIKE matcher. After a mismatch beyond a `%`, the matcher
can look for the next occurrence of the search literal's first byte.
The previous matcher retried at every byte. The underscore wildcard
still retries at every position. [LIKE patterns](docs/arch/optimizations.md#412-like-patterns)

With the Q13 rewrite on both sides, five paired runs saved **0.083 s**
in the sum of Q13 and Q16 execution medians. Q13 improved from 0.849 s
to 0.799 s and Q16 from 0.283 s to 0.250 s. CSV matched in every run.
The individual runs are in `build/tpch-total/like/runs.csv`.

### Full run with the two retained changes

Three paired runs per query on the original SQL and the same SF10 data
reduced the sum of the 22 execution medians from **18.224 s to 17.290 s**,
a saving of **0.935 s** against `ef2e87ef`. Both binaries used a
`RelWithDebInfo` build, 12 workers, CSV output, and the same persistent
JIT cache. The CSV matched in all 66 pairs. Q13 was the only changed
optimized plan. The pair-by-pair execution sums were:

| Round | Baseline (s) | Candidate (s) |
| --- | ---: | ---: |
| 1 | 17.697 | 17.434 |
| 2 | 18.626 | 17.664 |
| 3 | 18.261 | 16.922 |

Q13's median moved from 1.727 s to 0.948 s and was lower in all three
pairs. Q16's median in this suite moved from 0.272 s to 0.294 s, in the
opposite direction from the isolated LIKE comparison. The individual
timings are in `build/tpch-total/final/runs.csv`.

The target still needs about 2.1 s. In Q19 the predicate and runtime
filter reduced the 59.99 million decoded `lineitem` rows to 2,550 rows
before the join. On this dataset the string predicate columns use
Parquet dictionary encoding. Evaluating those predicates on dictionary
entries and decoding payload after selection would reduce per-morsel
work on Q19 and other selective scans.

### One fewer `lineitem` scan in Q17 and Q21

In Q17, a semi join first selects the wanted part keys and a window
computes the quantity average on those lines. The final `part` join
preserves the multiplicity of matching part rows. This replaces the
separate `lineitem` scan used by the correlated average.

In Q21, both existence tests can use the same per-order summaries.
The minimum and maximum supplier keys across all lines reveal whether
another supplier took part. The corresponding extrema for late lines
reveal whether another supplier was late. Each candidate row was itself
late, so its supplier occurs in both summaries.

Three isolated pairs per query, on the same final binary, returned
identical CSV. Execution medians went from **0.611 s to 0.464 s** for Q17
and from **1.490 s to 1.197 s** for Q21, a total of **0.440 s**. The gain
comes from changing the SQL and is separate from the full-suite result.
The SQL and samples are in `build/tpch-total/sql-rewrites/` and
`build/tpch-total/shared-lineitem/`.

## Hash-table layouts on the i5-11400F

Measured at `89cfe269`, with the original SF10 SQL, 12 workers, CSV
output and the persistent JIT cache. The machine has six physical cores,
512 KiB of L2 per core and 12 MiB of shared L3. The timings use the CLI
execution interval. Profiles ran separately from timing.

`aggregate:table=auto` starts each eligible table in Swiss and changes
layout when the table would grow and already holds at least the crossover
number of groups. The bound is `8 MiB / (row_bytes * state_words^1.5)`,
rounded down. Swiss capacities are powers of two, so the actual growth
boundary can be above the bound. `join:table=row` instead chooses a row
table at plan time for supported joins with a fixed build side. Changing
that option can also change the build-side policy.
[Aggregate table policy](docs/arch/aggregation.md#choosing-the-layout)

Three trials per layout over Q1, Q2, Q9, Q10, Q13, Q15, Q16, Q17
and Q18 gave the following execution medians. All three layouts returned
identical CSV in each comparison.

| Scope | Auto (s) | Swiss (s) | Row (s) |
| --- | ---: | ---: | ---: |
| Nine-query sum of medians | 8.275 | 8.621 | 8.158 |
| Q10 | 1.235 | 1.312 | 1.404 |
| Q13 | 0.936 | 0.968 | 0.978 |
| Q18 | 1.355 | 1.655 | 1.312 |

Two paired trials across Q3, Q5, Q7, Q9, Q10, Q13, Q18 and Q21 gave
**8.786 s** with row joins and **10.088 s** with legacy joins. Results
matched in every pair. These totals cover the selected queries.

With the aggregate mode kept on `auto`, two experimental binaries
changed only the 8 MiB constant. In three rounds over Q1, Q2, Q10,
Q13, Q15 and Q18, the totals at 1, 8 and 32 MiB were **5.714 s**,
**5.892 s** and **5.900 s** respectively. Q18 was faster at 1 MiB in one
of the three pairs, and at 8 MiB in all three pairs against 32 MiB. The
separate Q18 profiles show where the layout mattered. The aggregate that
groups 59.99 million rows by order used:

| Layout | Aggregate CPU (s) | Row tasks | Rehashes |
| --- | ---: | ---: | ---: |
| Swiss | 6.671 | 0/12 | 0 |
| Auto, 32 MiB | 5.755 | 12/12 | 12 |
| Auto, 8 MiB | 4.088 | 12/12 | 12 |
| Auto, 1 MiB | 4.131 | 12/12 | 12 |
| Row | 3.692 | 12/12 | 0 |

The existing 8 MiB constant gave nearly the same aggregate CPU time as
the earlier switch. Starting in rows avoided one migration per task, with
a 0.043 s difference in whole-query medians. The default stays at 8 MiB.

### Native code generation

The LLVM backend uses the detected host target (`rocketlake` here). The
actual Q18 JIT code uses `vpcmpeqb` with an AVX-512 mask register for
Swiss control-byte matching, followed by `kmovd` and `tzcnt` in the
probe. The Bloom probe uses `vpgatherqq`. Swiss probes cover 16 bytes
per group on x86. Cross-compiling the same Swiss matcher to generic
arm64-macOS produced an 8-byte NEON `cmeq.8b`. That comparison covers
the emitted instructions, with execution measured on x86 only.

The row table's primary entry walk is scalar. A prototype prefetched the
home entry 16 rows ahead for entry arrays of at least 1 MiB. Across
three paired rounds on Q9, Q10, Q13, Q18 and Q21 the sum of execution
medians moved from 6.314 s to 6.258 s, with mixed results by query and
matching CSV throughout. The prototype stays outside the engine.

In the Q18 profile the exchange before aggregation handled 59.99 million
rows and used 6.464 CPU seconds, compared with 4.088 for the aggregate.
A single-threaded read of the Parquet file in storage order found 15
million runs of equal `l_orderkey` with no decreases. This points to a
partial aggregate over adjacent equal keys before the first exchange.
It can combine each contiguous run without a local hash table. The final
aggregate would still combine a key split across batches or morsels.
There is no timing for this plan yet.

Samples, operator profiles, threshold builds and assembly are under
`build/tpch-hash-layouts/`.

## Q18: partial sums before the exchange

The original Q18 SQL now uses a streaming partial aggregate before the
first `lineitem` repartition. It folds adjacent equal keys in each batch.
The final aggregate combines the sums across batches and lanes, including
the 176 extra partial rows at batch boundaries.
[Partial sums over adjacent keys](docs/arch/aggregation.md#partial-sums-over-adjacent-keys)

The first exchange dropped from **59,986,052 to 15,000,176 rows** and
from **720 MB to 300 MB** of logical payload. In the separate operator
profiles, CPU time for the exchange and aggregation stages combined fell
from 10.552 s to 5.524 s. The new partial phase itself used 0.712 CPU s.

Against the preceding QDB build at `831bbfc5`, the median execution time
on the original SF10 SQL fell from **1.285 s to 0.876 s**, a reduction of
**31.8%**. The candidate won all seven pairs and returned identical CSV.
Both binaries used the same data, `RelWithDebInfo` configuration, 12
workers, CSV output and persistent JIT cache. The samples are in
`build/tpch-q18-runs/paired/runs.csv`.

A separate seven-pair comparison of the optimized QDB and DuckDB 1.5.5
used the same Parquet files, 12 threads and the QDB SQL with
`HAVING SUM(l_quantity) > 315` for both engines. After warmup,
the first engine alternated in each pair. QDB's median was **0.856 s** and
DuckDB's was **0.838 s**, 18 ms apart. All 75 rows matched in every pair
after normalizing numeric output. DuckDB execution is estimated from its
detailed profile as latency minus planning and optimizer time, using the
same method as the initial comparison. Raw profiles and samples are in
`build/tpch-q18-runs/duckdb/`.

| Pair | QDB baseline (s) | QDB with partial sums (s) | QDB in DuckDB comparison (s) | DuckDB (s) |
|---:|---:|---:|---:|---:|
| 1 | 1.312580 | 0.928143 | 0.863390 | 0.839057 |
| 2 | 1.278670 | 0.845178 | 0.893928 | 0.979674 |
| 3 | 1.322820 | 0.883387 | 0.844234 | 0.836435 |
| 4 | 1.202790 | 0.946243 | 0.909980 | 0.838402 |
| 5 | 1.212510 | 0.843946 | 0.849400 | 0.824729 |
| 6 | 1.284920 | 0.851096 | 0.823930 | 0.814081 |
| 7 | 1.348420 | 0.876066 | 0.856245 | 0.857015 |

An equivalent SQL rewrite also reuses the per-order sum to omit Q18's
second `lineitem` scan. With the new partial phase it ran in 0.765 s versus
1.295 s for the old binary and original SQL in five paired trials. The
CSV matched. This result applies to the SQL rewrite. Its inputs and
samples are in `build/tpch-q18-runs/rewritten/` and
`build/tpch-q18-runs/combined/`.
