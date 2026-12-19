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

qdb re-run 2026-12-06 in SQL mode at scale 1, one run per query on the
Apple M5 Pro, using the decimal Parquet dataset (`decimal/pq1`).

All 22 queries completed with status `OK`; no failures. Runner-reported totals:
processing **0.732 s**, CPU **4.002 s**. Compilation is excluded from processing:
planning **0.033 s**, kernel build **0.048 s**, JIT **5.447 s**.
The runner rounds cumulative totals to milliseconds after each query.
DuckDB 2.0.1 was re-run on 2026-12-19: best of 3 runs per query, 18 threads, on the same Parquet and the same query texts as qdb (`decimal/pq1`).
DataFusion complete-run totals: 0.970, 0.980, and 0.960 s.
ClickHouse complete-run total: 2.610 s.

| Query | qdb (s) | DuckDB (s) | DataFusion (s) | ClickHouse (s) | qdb ÷ DuckDB | qdb ÷ DataFusion | qdb ÷ ClickHouse |
| --- | --- | --- | --- | --- | --- | --- | --- |
| q1 | 0.033 | 0.060 | 0.06 | 0.09 | 0.55× | 0.55× | 0.37× |
| q2 | 0.020 | 0.044 | 0.03 | 0.13 | 0.45× | 0.67× | 0.15× |
| q3 | 0.043 | 0.059 | 0.04 | 0.13 | 0.73× | 1.07× | 0.33× |
| q4 | 0.025 | 0.048 | 0.03 | 0.09 | 0.52× | 0.83× | 0.28× |
| q5 | 0.037 | 0.058 | 0.04 | 0.14 | 0.64× | 0.92× | 0.26× |
| q6 | 0.016 | 0.039 | 0.02 | 0.08 | 0.41× | 0.80× | 0.20× |
| q7 | 0.030 | 0.059 | 0.05 | 0.13 | 0.51× | 0.60× | 0.23× |
| q8 | 0.042 | 0.062 | 0.04 | 0.16 | 0.68× | 1.05× | 0.26× |
| q9 | 0.063 | 0.091 | 0.06 | 0.19 | 0.69× | 1.05× | 0.33× |
| q10 | 0.044 | 0.089 | 0.06 | 0.14 | 0.49× | 0.73× | 0.31× |
| q11 | 0.012 | 0.037 | 0.02 | 0.09 | 0.32× | 0.60× | 0.13× |
| q12 | 0.030 | 0.049 | 0.03 | 0.11 | 0.61× | 1.00× | 0.27× |
| q13 | 0.073 | 0.169 | 0.08 | 0.15 | 0.43× | 0.91× | 0.49× |
| q14 | 0.018 | 0.049 | 0.03 | 0.08 | 0.37× | 0.60× | 0.22× |
| q15 | 0.017 | 0.043 | 0.02 | 0.09 | 0.40× | 0.85× | 0.19× |
| q16 | 0.035 | 0.054 | 0.03 | 0.09 | 0.65× | 1.17× | 0.39× |
| q17 | 0.029 | 0.051 | 0.06 | 0.09 | 0.57× | 0.48× | 0.32× |
| q18 | 0.042 | 0.054 | 0.11 | 0.09 | 0.78× | 0.38× | 0.47× |
| q19 | 0.035 | 0.051 | 0.04 | 0.11 | 0.69× | 0.88× | 0.32× |
| q20 | 0.029 | 0.058 | 0.03 | 0.13 | 0.50× | 0.97× | 0.22× |
| q21 | 0.042 | 0.084 | 0.06 | 0.21 | 0.50× | 0.70× | 0.20× |
| q22 | 0.017 | 0.052 | 0.02 | 0.09 | 0.33× | 0.85× | 0.19× |
| **total** | **0.732** | **1.360** | **0.960** | **2.610** | **0.54×** | **0.76×** | **0.28×** |

## Scale 10

qdb re-run 2026-12-06 in SQL mode at scale 10, one run per query on the
Apple M5 Pro, using the decimal Parquet dataset (`decimal/pq10`).

All 22 queries completed with status `OK`; no failures. Runner-reported totals:
processing **3.097 s**, CPU **42.366 s**. Compilation is excluded from processing:
planning **0.060 s**, kernel build **0.054 s**, JIT **5.598 s**.
The runner rounds cumulative totals to milliseconds after each query.
DuckDB 2.0.1 was re-run on 2026-12-19: best of 3 runs per query, 18 threads, on the same Parquet and the same query texts as qdb (`decimal/pq10`).
DataFusion complete-run totals: 4.220, 4.250, and 4.180 s.
ClickHouse complete-run total: 8.510 s.

| Query | qdb (s) | DuckDB (s) | DataFusion (s) | ClickHouse (s) | qdb ÷ DuckDB | qdb ÷ DataFusion | qdb ÷ ClickHouse |
| --- | --- | --- | --- | --- | --- | --- | --- |
| q1 | 0.175 | 0.183 | 0.21 | 0.38 | 0.96× | 0.83× | 0.46× |
| q2 | 0.091 | 0.077 | 0.08 | 0.20 | 1.18× | 1.14× | 0.45× |
| q3 | 0.149 | 0.174 | 0.13 | 0.50 | 0.86× | 1.15× | 0.30× |
| q4 | 0.090 | 0.110 | 0.08 | 0.24 | 0.82× | 1.12× | 0.38× |
| q5 | 0.132 | 0.157 | 0.19 | 0.65 | 0.84× | 0.69× | 0.20× |
| q6 | 0.087 | 0.093 | 0.10 | 0.19 | 0.94× | 0.87× | 0.46× |
| q7 | 0.183 | 0.157 | 0.25 | 0.37 | 1.17× | 0.73× | 0.49× |
| q8 | 0.159 | 0.177 | 0.21 | 0.52 | 0.90× | 0.76× | 0.31× |
| q9 | 0.268 | 0.364 | 0.32 | 1.11 | 0.74× | 0.84× | 0.24× |
| q10 | 0.289 | 0.350 | 0.30 | 0.48 | 0.83× | 0.96× | 0.60× |
| q11 | 0.041 | 0.067 | 0.04 | 0.12 | 0.61× | 1.02× | 0.34× |
| q12 | 0.118 | 0.121 | 0.10 | 0.33 | 0.98× | 1.18× | 0.36× |
| q13 | 0.165 | 0.266 | 0.14 | 0.40 | 0.62× | 1.18× | 0.41× |
| q14 | 0.095 | 0.144 | 0.10 | 0.23 | 0.66× | 0.95× | 0.41× |
| q15 | 0.078 | 0.113 | 0.09 | 0.32 | 0.69× | 0.87× | 0.24× |
| q16 | 0.082 | 0.100 | 0.07 | 0.15 | 0.82× | 1.17× | 0.55× |
| q17 | 0.139 | 0.144 | 0.29 | 0.31 | 0.97× | 0.48× | 0.45× |
| q18 | 0.149 | 0.172 | 0.66 | 0.29 | 0.87× | 0.23× | 0.51× |
| q19 | 0.151 | 0.152 | 0.15 | 0.37 | 0.99× | 1.01× | 0.41× |
| q20 | 0.129 | 0.164 | 0.14 | 0.34 | 0.79× | 0.92× | 0.38× |
| q21 | 0.259 | 0.266 | 0.43 | 0.82 | 0.97× | 0.60× | 0.32× |
| q22 | 0.068 | 0.161 | 0.10 | 0.19 | 0.42× | 0.68× | 0.36× |
| **total** | **3.097** | **3.712** | **4.180** | **8.510** | **0.83×** | **0.74×** | **0.36×** |

## Scale 100

qdb re-run 2026-12-06 in SQL mode at scale 100, one run per query on the
Apple M5 Pro, using the decimal Parquet dataset (`decimal/pq100`).

All 22 queries completed with status `OK`; no failures. Runner-reported totals:
processing **26.306 s**, CPU **431.557 s**. Compilation is excluded from processing:
planning **0.358 s**, kernel build **0.081 s**, JIT **6.017 s**.
The runner rounds cumulative totals to milliseconds after each query.
DuckDB 2.0.1 was re-run on 2026-12-19: best of 3 runs per query, 18 threads, on the same Parquet and the same query texts as qdb (`decimal/pq100`).
DataFusion complete-run totals: 65.210 and 62.680 s.
ClickHouse complete-run total: 360.240 s.

| Query | qdb (s) | DuckDB (s) | DataFusion (s) | ClickHouse (s) | qdb ÷ DuckDB | qdb ÷ DataFusion | qdb ÷ ClickHouse |
| --- | --- | --- | --- | --- | --- | --- | --- |
| q1 | 1.316 | 1.290 | 1.65 | 3.30 | 1.02× | 0.80× | 0.40× |
| q2 | 0.480 | 0.361 | 0.56 | 0.77 | 1.33× | 0.86× | 0.62× |
| q3 | 1.256 | 1.099 | 1.19 | 30.18 | 1.14× | 1.06× | 0.04× |
| q4 | 0.922 | 0.663 | 0.59 | 1.10 | 1.39× | 1.56× | 0.84× |
| q5 | 1.261 | 1.138 | 1.87 | 54.38 | 1.11× | 0.67× | 0.02× |
| q6 | 0.595 | 0.542 | 0.65 | 1.43 | 1.10× | 0.92× | 0.42× |
| q7 | 1.703 | 1.120 | 3.08 | 4.05 | 1.52× | 0.55× | 0.42× |
| q8 | 1.196 | 1.258 | 1.68 | 110.26 | 0.95× | 0.71× | 0.01× |
| q9 | 2.626 | 2.387 | 3.23 | 120.44 | 1.10× | 0.81× | 0.02× |
| q10 | 1.826 | 1.336 | 1.74 | 3.88 | 1.37× | 1.05× | 0.47× |
| q11 | 0.268 | 0.271 | 0.42 | 0.65 | 0.99× | 0.64× | 0.41× |
| q12 | 1.085 | 0.777 | 0.92 | 3.42 | 1.40× | 1.18× | 0.32× |
| q13 | 1.529 | 2.114 | 1.75 | 3.02 | 0.72× | 0.87× | 0.51× |
| q14 | 0.736 | 0.841 | 0.78 | 1.66 | 0.88× | 0.94× | 0.44× |
| q15 | 0.738 | 0.785 | 0.71 | 3.07 | 0.94× | 1.04× | 0.24× |
| q16 | 0.455 | 0.372 | 0.41 | 0.52 | 1.22× | 1.11× | 0.88× |
| q17 | 0.976 | 0.981 | 3.76 | 2.14 | 0.99× | 0.26× | 0.46× |
| q18 | 1.325 | 1.982 | 29.72 | 1.93 | 0.67× | 0.04× | 0.69× |
| q19 | 1.325 | 0.860 | 1.00 | 2.85 | 1.54× | 1.32× | 0.46× |
| q20 | 0.842 | 0.882 | 1.15 | 1.86 | 0.95× | 0.73× | 0.45× |
| q21 | 3.266 | 2.230 | 5.46 | 8.74 | 1.46× | 0.60× | 0.37× |
| q22 | 0.580 | 0.433 | 0.36 | 0.59 | 1.34× | 1.61× | 0.98× |
| **total** | **26.306** | **23.722** | **62.680** | **360.240** | **1.11×** | **0.42×** | **0.07×** |

## Distributed runs (4 nodes)

Distributed runs on a 4-node cluster were made on 2026-12-13 at scales 10 and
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
- **qdb:** `qdbd` from master `3617f3ae`, Debian packages 0.6.0-56 from
  Actions run 49040217834, one 4-node cluster, network poller epoll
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
  ClickHouse `clickhouse-client --time`. Each query is the best of 3 hot runs
  after 1 cold run; the page cache is dropped before each query's cold run.
  Loading into MergeTree, planning, JIT compilation and wall time are
  excluded. Totals are the sums of the per-query values. Ratios use the
  rounded values shown.

### Scale 10

All 22 queries completed on both systems. 20 of 22 qdb answers match DuckDB
2.0.1 on the same Parquet and queries; q11 and q17 differ as noted under the
table. Peak `qdbd` RSS per node: 0.7-0.8 GiB.

| Query | qdb (s) | ClickHouse (s) | qdb ÷ ClickHouse |
| --- | --- | --- | --- |
| q1 | 0.550 | 0.335 | 1.64× |
| q2\* | 0.155 | 0.421 | 0.37× |
| q3 | 0.543 | 4.601 | 0.12× |
| q4\* | 0.314 | 0.521 | 0.60× |
| q5 | 0.506 | 1.657 | 0.31× |
| q6 | 0.186 | 0.143 | 1.30× |
| q7 | 0.501 | 0.973 | 0.51× |
| q8 | 0.465 | 1.235 | 0.38× |
| q9 | 0.907 | 23.279 | 0.04× |
| q10 | 0.758 | 1.554 | 0.49× |
| q11 | 0.103† | 0.175 | 0.59× |
| q12 | 0.521 | 0.180 | 2.89× |
| q13 | 0.496 | 1.363 | 0.36× |
| q14 | 0.283 | 0.168 | 1.68× |
| q15 | 0.224 | 0.424 | 0.53× |
| q16 | 0.160 | 0.277 | 0.58× |
| q17\* | 0.476‡ | 0.933 | 0.51× |
| q18 | 0.477 | 4.489 | 0.11× |
| q19 | 0.571 | 0.341 | 1.67× |
| q20\* | 0.304 | 0.431 | 0.71× |
| q21\* | 0.947 | 2.382 | 0.40× |
| q22\* | 0.280 | 0.226 | 1.24× |
| **total** | **9.73** | **46.11** | **0.21×** |

\* Decorrelated rewrite for ClickHouse; qdb runs the original SQL.

† Same rows as DuckDB; rows with equal `value` (the `ORDER BY` key) come in a
different order.

‡ Differs in the last printed digit (decimal quotient scale #405 and
truncation #623).

### Scale 100

The qdb answers were compared with an earlier qdb run on the same data (no
DuckDB check at scale 100): all equal, except q11 (‡). Peak memory: `qdbd`
5.3-5.5 GiB RSS per node, `clickhouse-server` 5.8-6.3 GB RSS per node.
Loading into MergeTree took 282 s, plus 80 s for `OPTIMIZE TABLE ... FINAL`;
both are excluded from the times.

| Query | qdb (s) | ClickHouse (s) | qdb ÷ ClickHouse |
| --- | --- | --- | --- |
| q1 | 5.552 | 3.234 | 1.72× |
| q2\* | 1.562 | 5.110 | 0.31× |
| q3 | 5.775 | 67.810 | 0.09× |
| q4\* | 4.550 | 7.908 | 0.58× |
| q5 | 7.077 | 16.768 | 0.42× |
| q6 | 2.025 | 1.406 | 1.44× |
| q7 | 5.749 | 29.908 | 0.19× |
| q8 | 5.690 | 13.575 | 0.42× |
| q9 | 11.848 | `MEMORY_LIMIT_EXCEEDED`† | — |
| q10 | 7.691 | 55.289 | 0.14× |
| q11 | 1.133‡ | 2.004 | 0.57× |
| q12 | 5.046 | 2.072 | 2.44× |
| q13 | 4.912 | 46.637 | 0.11× |
| q14 | 2.788 | 1.872 | 1.49× |
| q15 | 2.575 | 2.705 | 0.95× |
| q16 | 1.682 | 3.437 | 0.49× |
| q17\* | 5.057 | 18.793 | 0.27× |
| q18 | 5.628 | `MEMORY_LIMIT_EXCEEDED`† | — |
| q19 | 5.402 | 3.611 | 1.50× |
| q20\* | 3.158 | 4.322 | 0.73× |
| q21\* | 13.207 | 90.729 | 0.15× |
| q22\* | 2.780 | 3.895 | 0.71× |
| **total, 20 queries completed by both** | **93.41** | **381.08** | **0.25×** |

\* Decorrelated rewrite for ClickHouse; qdb runs the original SQL.

† ClickHouse failed with `MEMORY_LIMIT_EXCEEDED` (server limit 5.71 GiB, 90% of
RAM). For q9 the cold run passed in 81.2 s and all 3 hot runs failed; q18
failed in all runs. The totals cover the 20 queries both systems completed;
qdb over all 22 queries: 110.89 s.

‡ Same rows as the earlier run; rows with equal `value` (the `ORDER BY` key)
come in a different order.

## Distributed runs, TPDE (1, 2 and 4 × CCX53)

Runs on 1, 2 and 4 Hetzner CCX53 nodes were made on 2026-12-13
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
- **qdb:** `qdbd` from master `3617f3ae`, Debian packages 0.6.0-56 from
  Actions run 49040217834, flags `--kernel:backend=tpde --actors:threads=4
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
18.1 GiB on 1 node, 11.3 GiB on 2, 7.6 GiB on 4; the extent allocator does
not return memory to the system.

| Query | 1 node (s) | 2 nodes (s) | 4 nodes (s) | 1 node ÷ 4 nodes |
| --- | --- | --- | --- | --- |
| q1 | 9.425 | 4.780 | 2.431 | 3.88× |
| q2 | 0.950 | 0.901 | 0.668 | 1.42× |
| q3 | 2.016 | 1.275 | 0.998 | 2.02× |
| q4 | 1.512 | 0.877 | 0.557 | 2.71× |
| q5 | 2.244 | 1.484 | 0.958 | 2.34× |
| q6 | 1.299 | 0.657 | 0.334 | 3.89× |
| q7 | 2.065 | 1.465 | 0.856 | 2.41× |
| q8 | 1.729 | 1.164 | 0.772 | 2.24× |
| q9 | 5.178 | 4.087 | 2.611 | 1.98× |
| q10 | 2.937 | 3.248 | 2.043 | 1.44× |
| q11† | 0.454 | 0.337 | 0.219 | 2.07× |
| q12 | 1.998 | 1.166 | 0.783 | 2.55× |
| q13 | 2.565 | 1.943 | 1.172 | 2.19× |
| q14 | 1.178 | 0.690 | 0.492 | 2.39× |
| q15 | 1.867 | 1.242 | 0.625 | 2.99× |
| q16 | 0.788 | 0.704 | 0.545 | 1.45× |
| q17 | 1.597 | 0.875 | 0.520 | 3.07× |
| q18 | 2.413 | 2.371 | 1.428 | 1.69× |
| q19 | 4.196 | 2.256 | 1.323 | 3.17× |
| q20 | 1.234 | 0.784 | 0.720 | 1.71× |
| q21 | 4.342 | 2.581 | 1.736 | 2.50× |
| q22 | 1.418 | 1.413 | 1.036 | 1.37× |
| **total** | **53.40** | **36.30** | **22.83** | **2.34×** |

† On 1 and 2 nodes q11 returns the same rows as the reference, but rows with
equal `value` (the `ORDER BY` key) come in a different order.
