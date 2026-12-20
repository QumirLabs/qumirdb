# TPC-H benchmark results

See the [benchmark index](README.md) for the test machine, engine builds,
measurement definitions, coverage, and summary across benchmarks.

DataFusion CLI 55.2.0 was run on 2026-10-25 with 18 target partitions. Its
column shows the fastest complete run by reported total: the third run at
scales 1 and 10 and the second at scale 100. Before timing, the runner removes
the precision suffix from Q1's day interval and translates qgen's trailing
`ROWNUM` clause to `LIMIT` (or removes its `-1` no-limit sentinel). It also
materializes Q15's `revenue0` aggregate once so both references use the same
floating-point result. Each timing includes CLI startup, Parquet table
registration, query execution, and CSV output. Ratios to DataFusion use the
rounded values shown in the tables. The complete-run totals are listed above
each scale's table.

ClickHouse local 26.9.1.347 (official build) runs were supplied on 2026-11-08
for scales 1, 10 and 100, with 18 threads and one measurement per query over
`pq1`, `pq10` and `pq100`. Times are full process wall-clock time, as defined
in the benchmark index. Ratios to ClickHouse use the rounded qdb values shown
in the tables.

## Scale 1

qdb re-run 2026-12-19 (master `0053921`) in SQL mode at scale 1, one run per query on the
Apple M5 Pro, using the decimal Parquet dataset (`decimal/pq1`).

All 22 queries completed with status `OK`; no failures. Runner-reported totals:
processing **0.532 s**, CPU **2.903 s**. Compilation is excluded from processing:
planning **0.051 s**, kernel build **0.110 s**, JIT **6.137 s**.
The runner rounds cumulative totals to milliseconds after each query.
DuckDB 2.0.1 was re-run on 2026-12-19: best of 3 runs per query, 18 threads, on the same Parquet and the same query texts as qdb (`decimal/pq1`).
DataFusion complete-run totals: 0.970, 0.980, and 0.960 s.
ClickHouse complete-run total: 2.610 s.
Answers were compared with DuckDB 2.0.1 on the same Parquet and the same query texts: 21 of 22 answers are identical; q17 differs as noted under the table.

| Query | qdb (s) | DuckDB (s) | DataFusion (s) | ClickHouse (s) | qdb ÷ DuckDB | qdb ÷ DataFusion | qdb ÷ ClickHouse |
| --- | --- | --- | --- | --- | --- | --- | --- |
| q1 | 0.020 | 0.060 | 0.06 | 0.09 | 0.33× | 0.33× | 0.22× |
| q2 | 0.014 | 0.044 | 0.03 | 0.13 | 0.32× | 0.47× | 0.11× |
| q3 | 0.026 | 0.059 | 0.04 | 0.13 | 0.44× | 0.65× | 0.20× |
| q4 | 0.015 | 0.048 | 0.03 | 0.09 | 0.31× | 0.50× | 0.17× |
| q5 | 0.027 | 0.058 | 0.04 | 0.14 | 0.47× | 0.67× | 0.19× |
| q6 | 0.012 | 0.039 | 0.02 | 0.08 | 0.31× | 0.60× | 0.15× |
| q7 | 0.020 | 0.059 | 0.05 | 0.13 | 0.34× | 0.40× | 0.15× |
| q8 | 0.027 | 0.062 | 0.04 | 0.16 | 0.44× | 0.67× | 0.17× |
| q9 | 0.050 | 0.091 | 0.06 | 0.19 | 0.55× | 0.83× | 0.26× |
| q10 | 0.036 | 0.089 | 0.06 | 0.14 | 0.40× | 0.60× | 0.26× |
| q11 | 0.008 | 0.037 | 0.02 | 0.09 | 0.22× | 0.40× | 0.09× |
| q12 | 0.017 | 0.049 | 0.03 | 0.11 | 0.35× | 0.57× | 0.15× |
| q13 | 0.072 | 0.169 | 0.08 | 0.15 | 0.43× | 0.90× | 0.48× |
| q14 | 0.017 | 0.049 | 0.03 | 0.08 | 0.35× | 0.57× | 0.21× |
| q15 | 0.012 | 0.043 | 0.02 | 0.09 | 0.28× | 0.60× | 0.13× |
| q16 | 0.024 | 0.054 | 0.03 | 0.09 | 0.44× | 0.80× | 0.27× |
| q17 | 0.019‡ | 0.051 | 0.06 | 0.09 | 0.37× | 0.32× | 0.21× |
| q18 | 0.032 | 0.054 | 0.11 | 0.09 | 0.59× | 0.29× | 0.36× |
| q19 | 0.018 | 0.051 | 0.04 | 0.11 | 0.35× | 0.45× | 0.16× |
| q20 | 0.023 | 0.058 | 0.03 | 0.13 | 0.40× | 0.77× | 0.18× |
| q21 | 0.030 | 0.084 | 0.06 | 0.21 | 0.36× | 0.50× | 0.14× |
| q22 | 0.013 | 0.052 | 0.02 | 0.09 | 0.25× | 0.65× | 0.14× |
| **total** | **0.532** | **1.360** | **0.960** | **2.610** | **0.39×** | **0.55×** | **0.20×** |

‡ q17 `avg_yearly`: qdb prints 2 decimals (326681.61); DuckDB prints a DOUBLE (326681.61285714287).

## Scale 10

qdb re-run 2026-12-19 (master `0053921`) in SQL mode at scale 10, one run per query on the
Apple M5 Pro, using the decimal Parquet dataset (`decimal/pq10`).

All 22 queries completed with status `OK`; no failures. Runner-reported totals:
processing **2.180 s**, CPU **29.286 s**. Compilation is excluded from processing:
planning **0.079 s**, kernel build **0.111 s**, JIT **6.328 s**.
The runner rounds cumulative totals to milliseconds after each query.
DuckDB 2.0.1 was re-run on 2026-12-19: best of 3 runs per query, 18 threads, on the same Parquet and the same query texts as qdb (`decimal/pq10`).
DataFusion complete-run totals: 4.220, 4.250, and 4.180 s.
ClickHouse complete-run total: 8.510 s.
Answers were compared with DuckDB 2.0.1 on the same Parquet and the same query texts: 19 of 22 answers are identical; q1, q11 and q17 differ as noted under the table.

| Query | qdb (s) | DuckDB (s) | DataFusion (s) | ClickHouse (s) | qdb ÷ DuckDB | qdb ÷ DataFusion | qdb ÷ ClickHouse |
| --- | --- | --- | --- | --- | --- | --- | --- |
| q1 | 0.092§ | 0.183 | 0.21 | 0.38 | 0.50× | 0.44× | 0.24× |
| q2 | 0.065 | 0.077 | 0.08 | 0.20 | 0.84× | 0.81× | 0.33× |
| q3 | 0.098 | 0.174 | 0.13 | 0.50 | 0.56× | 0.75× | 0.20× |
| q4 | 0.055 | 0.110 | 0.08 | 0.24 | 0.50× | 0.69× | 0.23× |
| q5 | 0.098 | 0.157 | 0.19 | 0.65 | 0.62× | 0.52× | 0.15× |
| q6 | 0.047 | 0.093 | 0.10 | 0.19 | 0.51× | 0.47× | 0.25× |
| q7 | 0.101 | 0.157 | 0.25 | 0.37 | 0.64× | 0.40× | 0.27× |
| q8 | 0.104 | 0.177 | 0.21 | 0.52 | 0.59× | 0.50× | 0.20× |
| q9 | 0.222 | 0.364 | 0.32 | 1.11 | 0.61× | 0.69× | 0.20× |
| q10 | 0.244 | 0.350 | 0.30 | 0.48 | 0.70× | 0.81× | 0.51× |
| q11 | 0.029† | 0.067 | 0.04 | 0.12 | 0.43× | 0.72× | 0.24× |
| q12 | 0.063 | 0.121 | 0.10 | 0.33 | 0.52× | 0.63× | 0.19× |
| q13 | 0.165 | 0.266 | 0.14 | 0.40 | 0.62× | 1.18× | 0.41× |
| q14 | 0.077 | 0.144 | 0.10 | 0.23 | 0.53× | 0.77× | 0.33× |
| q15 | 0.060 | 0.113 | 0.09 | 0.32 | 0.53× | 0.67× | 0.19× |
| q16 | 0.057 | 0.100 | 0.07 | 0.15 | 0.57× | 0.81× | 0.38× |
| q17 | 0.090‡ | 0.144 | 0.29 | 0.31 | 0.62× | 0.31× | 0.29× |
| q18 | 0.125 | 0.172 | 0.66 | 0.29 | 0.73× | 0.19× | 0.43× |
| q19 | 0.080 | 0.152 | 0.15 | 0.37 | 0.53× | 0.53× | 0.22× |
| q20 | 0.112 | 0.164 | 0.14 | 0.34 | 0.68× | 0.80× | 0.33× |
| q21 | 0.140 | 0.266 | 0.43 | 0.82 | 0.53× | 0.33× | 0.17× |
| q22 | 0.056 | 0.161 | 0.10 | 0.19 | 0.35× | 0.56× | 0.29× |
| **total** | **2.180** | **3.712** | **4.180** | **8.510** | **0.59×** | **0.52×** | **0.26×** |

† Same rows as DuckDB; rows with equal `value` (the `ORDER BY` key) come in a different order.

‡ q17 `avg_yearly`: qdb prints 2 decimals and cuts the quotient (3186135.45); DuckDB prints a DOUBLE (3186135.455714286).

§ q1: one DOUBLE value differs in the last digit (0.05000657454024321 and 0.0500065745402432).

## Scale 100

qdb re-run 2026-12-19 (master `0053921`) in SQL mode at scale 100, one run per query on the
Apple M5 Pro, using the decimal Parquet dataset (`decimal/pq100`).

All 22 queries completed with status `OK`; no failures. Runner-reported totals:
processing **19.828 s**, CPU **327.525 s**. Compilation is excluded from processing:
planning **0.399 s**, kernel build **0.140 s**, JIT **6.380 s**.
The runner rounds cumulative totals to milliseconds after each query.
DuckDB 2.0.1 was re-run on 2026-12-19: best of 3 runs per query, 18 threads, on the same Parquet and the same query texts as qdb (`decimal/pq100`).
DataFusion complete-run totals: 65.210 and 62.680 s.
ClickHouse complete-run total: 360.240 s.
Answers were compared with DuckDB 2.0.1 on the same Parquet and the same query texts: 20 of 22 answers are identical; q1 and q11 differ as noted under the table.

| Query | qdb (s) | DuckDB (s) | DataFusion (s) | ClickHouse (s) | qdb ÷ DuckDB | qdb ÷ DataFusion | qdb ÷ ClickHouse |
| --- | --- | --- | --- | --- | --- | --- | --- |
| q1 | 0.878§ | 1.290 | 1.65 | 3.30 | 0.68× | 0.53× | 0.27× |
| q2 | 0.391 | 0.361 | 0.56 | 0.77 | 1.08× | 0.70× | 0.51× |
| q3 | 1.004 | 1.099 | 1.19 | 30.18 | 0.91× | 0.84× | 0.03× |
| q4 | 0.629 | 0.663 | 0.59 | 1.10 | 0.95× | 1.07× | 0.57× |
| q5 | 0.993 | 1.138 | 1.87 | 54.38 | 0.87× | 0.53× | 0.02× |
| q6 | 0.422 | 0.542 | 0.65 | 1.43 | 0.78× | 0.65× | 0.30× |
| q7 | 1.057 | 1.120 | 3.08 | 4.05 | 0.94× | 0.34× | 0.26× |
| q8 | 1.008 | 1.258 | 1.68 | 110.26 | 0.80× | 0.60× | 0.01× |
| q9 | 2.227 | 2.387 | 3.23 | 120.44 | 0.93× | 0.69× | 0.02× |
| q10 | 1.434 | 1.336 | 1.74 | 3.88 | 1.07× | 0.82× | 0.37× |
| q11 | 0.209† | 0.271 | 0.42 | 0.65 | 0.77× | 0.50× | 0.32× |
| q12 | 0.593 | 0.777 | 0.92 | 3.42 | 0.76× | 0.64× | 0.17× |
| q13 | 1.478 | 2.114 | 1.75 | 3.02 | 0.70× | 0.84× | 0.49× |
| q14 | 0.698 | 0.841 | 0.78 | 1.66 | 0.83× | 0.89× | 0.42× |
| q15 | 0.666 | 0.785 | 0.71 | 3.07 | 0.85× | 0.94× | 0.22× |
| q16 | 0.316 | 0.372 | 0.41 | 0.52 | 0.85× | 0.77× | 0.61× |
| q17 | 0.827 | 0.981 | 3.76 | 2.14 | 0.84× | 0.22× | 0.39× |
| q18 | 1.174 | 1.982 | 29.72 | 1.93 | 0.59× | 0.04× | 0.61× |
| q19 | 0.773 | 0.860 | 1.00 | 2.85 | 0.90× | 0.77× | 0.27× |
| q20 | 0.724 | 0.882 | 1.15 | 1.86 | 0.82× | 0.63× | 0.39× |
| q21 | 1.809 | 2.230 | 5.46 | 8.74 | 0.81× | 0.33× | 0.21× |
| q22 | 0.518 | 0.433 | 0.36 | 0.59 | 1.20× | 1.44× | 0.88× |
| **total** | **19.828** | **23.722** | **62.680** | **360.240** | **0.84×** | **0.32×** | **0.06×** |

† Same rows as DuckDB; rows with equal `value` (the `ORDER BY` key) come in a different order.

§ q1: one DOUBLE value differs in the last digit (0.05000130433965412 and 0.05000130433965413).

## Distributed runs (4 nodes)

Distributed runs on a 4-node cluster were made on 2026-12-20 at scales 10 and
100. They are separate from the single-machine results above and are not
included in the benchmark index summary. ClickHouse was not rerun: its columns
come from the 2026-11-14/15 run with ClickHouse 26.8.37 (the LTS series), and
the ratios are recomputed from the new qdb values.

### Cluster

- **Hardware:** 4 × Hetzner Cloud CCX13 (2 dedicated vCPU, 8 GB RAM, about
  75 GB usable local disk each), location fsn1, private network between the
  nodes (MTU 1450), image ubuntu-26.04.
- **CPU and OS:** AMD EPYC Milan (`lscpu`: `AMD EPYC-Milan Processor`) on all
  four nodes. The 2 vCPU are one core with 2 SMT threads, with 512 KiB L2 and
  32 MiB L3; no AVX-512. Ubuntu 26.04.1 LTS, kernel 7.0.0-44-generic.
- **Data:** TPC-H Parquet with decimals stored as INT64 (the decimal datasets),
  a full copy on every node.
- **qdb:** `qdbd` from master `78b25a3e`, Debian packages 0.6.0-66 from
  Actions run 50622819455, one 4-node cluster, network poller epoll
  (`--net:poller=epoll`), four actor threads
  (`--actors:threads=4`), extent memory allocator
  (`--memory:allocator=extent`). Queries are the `benchmark/tpch` templates
  with Q11 FRACTION = 0.0001/SF (#621). qdb runs the original TPC-H SQL.
- **ClickHouse:** 26.8.37, MergeTree tables, set up following the
  [ClickHouse TPC-H guide](https://clickhouse.com/docs/getting-started/example-datasets/tpch)
  and the DDL from ClickHouse's `tests/benchmarks/tpc-h` (UInt32/Int32,
  Decimal(12,2), FixedString, PRIMARY KEY per spec). The 4-shard layout is
  ours; the guide does not describe one:
  - `lineitem` and `orders` are sharded by `orderkey`; `nation`, `region`,
    `supplier`, `customer`, `part` and `partsupp` are fully copied to every
    node.
  - `distributed_product_mode=local`, `join_use_nulls=1`; q17 and q20 use
    `GLOBAL JOIN`.
  - After loading, `OPTIMIZE TABLE ... FINAL`.
  - ClickHouse 26.8 does not run correlated subqueries on Distributed tables,
    so q2, q4, q17, q20, q21 and q22 (marked \*) are decorrelated rewrites
    for ClickHouse only.
- **Measurement:** execution time only: qdb `X-Qdb-Execute-Seconds`,
  ClickHouse `clickhouse-client --time`. Each query value is the mean of two
  passes, each the best of 3 hot runs after 1 cold run; the page cache is
  dropped before each query's cold run.
  Loading into MergeTree, planning, JIT compilation and wall time are
  excluded. Totals are the sums of the per-query values. Ratios use the
  rounded values shown.

### Scale 10

All 22 queries completed on both systems. 20 of 22 qdb answers match DuckDB
2.0.1 on the same Parquet and queries; q11 and q17 differ as noted under the
table. Peak `qdbd` RSS per node: 0.6-0.7 GiB.

| Query | qdb (s) | ClickHouse (s) | qdb ÷ ClickHouse |
| --- | --- | --- | --- |
| q1 | 0.419 | 0.335 | 1.25× |
| q2\* | 0.127 | 0.421 | 0.30× |
| q3 | 0.440 | 4.601 | 0.10× |
| q4\* | 0.236 | 0.521 | 0.45× |
| q5 | 0.415 | 1.657 | 0.25× |
| q6 | 0.176 | 0.143 | 1.23× |
| q7 | 0.422 | 0.973 | 0.43× |
| q8 | 0.416 | 1.235 | 0.34× |
| q9 | 0.841 | 23.279 | 0.04× |
| q10 | 0.668 | 1.554 | 0.43× |
| q11 | 0.069† | 0.175 | 0.39× |
| q12 | 0.269 | 0.180 | 1.49× |
| q13 | 0.618 | 1.363 | 0.45× |
| q14 | 0.287 | 0.168 | 1.71× |
| q15 | 0.246 | 0.424 | 0.58× |
| q16 | 0.155 | 0.277 | 0.56× |
| q17\* | 0.305‡ | 0.933 | 0.33× |
| q18 | 0.540 | 4.489 | 0.12× |
| q19 | 0.311 | 0.341 | 0.91× |
| q20\* | 0.235 | 0.431 | 0.55× |
| q21\* | 0.602 | 2.382 | 0.25× |
| q22\* | 0.167 | 0.226 | 0.74× |
| **total** | **7.96** | **46.11** | **0.17×** |

\* Decorrelated rewrite for ClickHouse; qdb runs the original SQL.

† Same rows as DuckDB; rows with equal `value` (the `ORDER BY` key) come in a
different order.

‡ Differs in the last printed digit (decimal quotient scale #405 and
truncation #623).

### Scale 100

The qdb answers were compared with an earlier qdb run on the same data (no
DuckDB check at scale 100): all equal, except q11 (‡), and q3 and q18, which
need review (§). Peak memory: `qdbd` 4.5-4.9 GiB RSS per node,
`clickhouse-server` 5.8-6.3 GB RSS per node.
Loading into MergeTree took 282 s, plus 80 s for `OPTIMIZE TABLE ... FINAL`;
both are excluded from the times.

| Query | qdb (s) | ClickHouse (s) | qdb ÷ ClickHouse |
| --- | --- | --- | --- |
| q1 | 4.129 | 3.234 | 1.28× |
| q2\* | 1.249 | 5.110 | 0.24× |
| q3 | 4.631§ | 67.810 | 0.07× |
| q4\* | 2.853 | 7.908 | 0.36× |
| q5 | 4.969 | 16.768 | 0.30× |
| q6 | 1.733 | 1.406 | 1.23× |
| q7 | 4.494 | 29.908 | 0.15× |
| q8 | 4.217 | 13.575 | 0.31× |
| q9 | 10.147 | `MEMORY_LIMIT_EXCEEDED`† | — |
| q10 | 6.363 | 55.289 | 0.12× |
| q11 | 0.655‡ | 2.004 | 0.33× |
| q12 | 2.693 | 2.072 | 1.30× |
| q13 | 5.154 | 46.637 | 0.11× |
| q14 | 2.708 | 1.872 | 1.45× |
| q15 | 2.466 | 2.705 | 0.91× |
| q16 | 1.412 | 3.437 | 0.41× |
| q17\* | 2.831 | 18.793 | 0.15× |
| q18 | 5.957§ | `MEMORY_LIMIT_EXCEEDED`† | — |
| q19 | 3.039 | 3.611 | 0.84× |
| q20\* | 2.755 | 4.322 | 0.64× |
| q21\* | 7.642 | 90.729 | 0.08× |
| q22\* | 1.764 | 3.895 | 0.45× |
| **total, 20 queries completed by both** | **67.76** | **381.08** | **0.18×** |

\* Decorrelated rewrite for ClickHouse; qdb runs the original SQL.

† ClickHouse failed with `MEMORY_LIMIT_EXCEEDED` (server limit 5.71 GiB, 90% of
RAM). For q9 the cold run passed in 81.2 s and all 3 hot runs failed; q18
failed in all runs. The totals cover the 20 queries both systems completed;
qdb over all 22 queries: 83.86 s.

‡ Same rows as the earlier run; rows with equal `value` (the `ORDER BY` key)
come in a different order.

§ The query has a `LIMIT`, and the result differs from the earlier run at the
limit boundary; ties at the boundary are not proven.

## Distributed runs, TPDE (1, 2 and 4 × CCX53)

Runs on 1, 2 and 4 Hetzner CCX53 nodes were made on 2026-12-19
at scale 100, qdb only. They are separate from the single-machine results above
and are not included in the benchmark index summary.

### Cluster

- **Hardware:** Hetzner Cloud CCX53 (32 dedicated vCPU, 128 GB RAM), location
  fsn1, private network between the nodes (MTU 1450), image ubuntu-26.04. The
  same stand ran 4 nodes, then 2 (nodes 3 and 4 removed), then 1.
- **CPU and OS:** AMD EPYC Milan (`lscpu`: `AMD EPYC-Milan Processor`) on all
  nodes. The 32 vCPU are 16 cores with 2 SMT threads each, with 512 KiB L2 per
  core and 32 MiB L3; no AVX-512. Ubuntu 26.04.1 LTS, kernel 7.0.0-44-generic.
- **Data:** TPC-H SF100 Parquet with decimals stored as INT64 (the decimal
  datasets), a full copy on every node.
- **qdb:** `qdbd` from master `00539211`, Debian packages 0.6.0-65 from
  Actions run 50535298934, flags `--kernel:backend=tpde --actors:threads=4
  --memory:allocator=extent` (kernels built by TPDE, four actor threads,
  extent memory allocator). The plan width is
  nodes × 32. The 1-node runs use the same `qdbd` cluster with one node.
  Queries are the `benchmark/tpch` templates; qdb runs the original TPC-H SQL.
- **Measurement:** execution time only (`X-Qdb-Execute-Seconds`). Each query
  is the best of 3 hot runs after 1 cold run; the page cache is dropped on all
  nodes before the cold run. Planning, kernel build and wall time are
  excluded. Totals are the sums of the per-query values; the last column is
  the 1-node time divided by the 4-node time. Ratios use the rounded values
  shown.

### Scale 100

All 22 queries completed in all three configurations. The answers were
compared with an earlier qdb run on the same data (no DuckDB check at scale
100): all equal, except q11 on 1 and 2 nodes (†). Peak `qdbd` RSS per node:
16.6 GiB on 1 node, 11.1 GiB on 2, 7.6 GiB on 4; the extent allocator does
not return memory to the system.

| Query | 1 node (s) | 2 nodes (s) | 4 nodes (s) | 1 node ÷ 4 nodes |
| --- | --- | --- | --- | --- |
| q1 | 8.504 | 4.338 | 2.574 | 3.30× |
| q2 | 0.769 | 0.578 | 0.652 | 1.18× |
| q3 | 2.166 | 1.269 | 1.050 | 2.06× |
| q4 | 1.396 | 0.794 | 0.543 | 2.57× |
| q5 | 1.909 | 1.142 | 1.044 | 1.83× |
| q6 | 0.707 | 0.367 | 0.224 | 3.16× |
| q7 | 1.917 | 1.158 | 0.889 | 2.16× |
| q8 | 1.501 | 0.880 | 0.877 | 1.71× |
| q9 | 5.115 | 2.850 | 2.756 | 1.86× |
| q10 | 2.698 | 2.212 | 2.118 | 1.27× |
| q11† | 0.372 | 0.222 | 0.231 | 1.61× |
| q12 | 0.966 | 0.561 | 0.419 | 2.31× |
| q13 | 2.404 | 1.561 | 1.139 | 2.11× |
| q14 | 1.001 | 0.576 | 0.519 | 1.93× |
| q15 | 0.963 | 0.608 | 0.429 | 2.24× |
| q16 | 0.769 | 0.506 | 0.513 | 1.50× |
| q17 | 1.306 | 0.697 | 0.491 | 2.66× |
| q18 | 2.238 | 1.660 | 1.469 | 1.52× |
| q19 | 3.225 | 1.656 | 1.000 | 3.23× |
| q20 | 1.135 | 0.644 | 0.677 | 1.68× |
| q21 | 3.592 | 2.071 | 1.622 | 2.21× |
| q22 | 1.330 | 0.882 | 0.794 | 1.68× |
| **total** | **45.98** | **27.23** | **22.03** | **2.09×** |

† On 1 and 2 nodes q11 returns the same rows as the reference, but rows with
equal `value` (the `ORDER BY` key) come in a different order.
