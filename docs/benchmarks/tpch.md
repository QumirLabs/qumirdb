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
The DuckDB column is still the 2026-08-22 run.
DataFusion complete-run totals: 0.970, 0.980, and 0.960 s.
ClickHouse complete-run total: 2.610 s.

| Query | qdb (s) | DuckDB (s) | DataFusion (s) | ClickHouse (s) | qdb ÷ DuckDB | qdb ÷ DataFusion | qdb ÷ ClickHouse |
| --- | --- | --- | --- | --- | --- | --- | --- |
| q1 | 0.033 | 0.070 | 0.06 | 0.09 | 0.47× | 0.55× | 0.37× |
| q2 | 0.020 | 0.030 | 0.03 | 0.13 | 0.67× | 0.67× | 0.15× |
| q3 | 0.043 | 0.050 | 0.04 | 0.13 | 0.86× | 1.07× | 0.33× |
| q4 | 0.025 | 0.040 | 0.03 | 0.09 | 0.61× | 0.83× | 0.28× |
| q5 | 0.037 | 0.050 | 0.04 | 0.14 | 0.74× | 0.92× | 0.26× |
| q6 | 0.016 | 0.030 | 0.02 | 0.08 | 0.53× | 0.80× | 0.20× |
| q7 | 0.030 | 0.050 | 0.05 | 0.13 | 0.60× | 0.60× | 0.23× |
| q8 | 0.042 | 0.050 | 0.04 | 0.16 | 0.84× | 1.05× | 0.26× |
| q9 | 0.063 | 0.080 | 0.06 | 0.19 | 0.78× | 1.05× | 0.33× |
| q10 | 0.044 | 0.080 | 0.06 | 0.14 | 0.55× | 0.73× | 0.31× |
| q11 | 0.012 | 0.020 | 0.02 | 0.09 | 0.58× | 0.60× | 0.13× |
| q12 | 0.030 | 0.040 | 0.03 | 0.11 | 0.74× | 1.00× | 0.27× |
| q13 | 0.073 | 0.150 | 0.08 | 0.15 | 0.48× | 0.91× | 0.49× |
| q14 | 0.018 | 0.040 | 0.03 | 0.08 | 0.46× | 0.60× | 0.22× |
| q15 | 0.017 | 0.030 | 0.02 | 0.09 | 0.57× | 0.85× | 0.19× |
| q16 | 0.035 | 0.040 | 0.03 | 0.09 | 0.88× | 1.17× | 0.39× |
| q17 | 0.029 | 0.030 | 0.06 | 0.09 | 0.98× | 0.48× | 0.32× |
| q18 | 0.042 | 0.060 | 0.11 | 0.09 | 0.69× | 0.38× | 0.47× |
| q19 | 0.035 | 0.050 | 0.04 | 0.11 | 0.70× | 0.88× | 0.32× |
| q20 | 0.029 | 0.050 | 0.03 | 0.13 | 0.59× | 0.97× | 0.22× |
| q21 | 0.042 | 0.100 | 0.06 | 0.21 | 0.42× | 0.70× | 0.20× |
| q22 | 0.017 | 0.030 | 0.02 | 0.09 | 0.56× | 0.85× | 0.19× |
| **total** | **0.732** | **1.17** | **0.960** | **2.610** | **0.63×** | **0.76×** | **0.28×** |

## Scale 10

qdb re-run 2026-12-06 in SQL mode at scale 10, one run per query on the
Apple M5 Pro, using the decimal Parquet dataset (`decimal/pq10`).

All 22 queries completed with status `OK`; no failures. Runner-reported totals:
processing **3.097 s**, CPU **42.366 s**. Compilation is excluded from processing:
planning **0.060 s**, kernel build **0.054 s**, JIT **5.598 s**.
The runner rounds cumulative totals to milliseconds after each query.
The DuckDB column is still the 2026-08-22 run.
DataFusion complete-run totals: 4.220, 4.250, and 4.180 s.
ClickHouse complete-run total: 8.510 s.

| Query | qdb (s) | DuckDB (s) | DataFusion (s) | ClickHouse (s) | qdb ÷ DuckDB | qdb ÷ DataFusion | qdb ÷ ClickHouse |
| --- | --- | --- | --- | --- | --- | --- | --- |
| q1 | 0.175 | 0.260 | 0.21 | 0.38 | 0.67× | 0.83× | 0.46× |
| q2 | 0.091 | 0.060 | 0.08 | 0.20 | 1.52× | 1.14× | 0.45× |
| q3 | 0.149 | 0.170 | 0.13 | 0.50 | 0.88× | 1.15× | 0.30× |
| q4 | 0.090 | 0.110 | 0.08 | 0.24 | 0.81× | 1.12× | 0.38× |
| q5 | 0.132 | 0.170 | 0.19 | 0.65 | 0.77× | 0.69× | 0.20× |
| q6 | 0.087 | 0.110 | 0.10 | 0.19 | 0.79× | 0.87× | 0.46× |
| q7 | 0.183 | 0.170 | 0.25 | 0.37 | 1.08× | 0.73× | 0.49× |
| q8 | 0.159 | 0.180 | 0.21 | 0.52 | 0.88× | 0.76× | 0.31× |
| q9 | 0.268 | 0.340 | 0.32 | 1.11 | 0.79× | 0.84× | 0.24× |
| q10 | 0.289 | 0.360 | 0.30 | 0.48 | 0.80× | 0.96× | 0.60× |
| q11 | 0.041 | 0.050 | 0.04 | 0.12 | 0.83× | 1.02× | 0.34× |
| q12 | 0.118 | 0.130 | 0.10 | 0.33 | 0.91× | 1.18× | 0.36× |
| q13 | 0.165 | 0.250 | 0.14 | 0.40 | 0.66× | 1.18× | 0.41× |
| q14 | 0.095 | 0.160 | 0.10 | 0.23 | 0.60× | 0.95× | 0.41× |
| q15 | 0.078 | 0.110 | 0.09 | 0.32 | 0.71× | 0.87× | 0.24× |
| q16 | 0.082 | 0.090 | 0.07 | 0.15 | 0.91× | 1.17× | 0.55× |
| q17 | 0.139 | 0.150 | 0.29 | 0.31 | 0.93× | 0.48× | 0.45× |
| q18 | 0.149 | 0.220 | 0.66 | 0.29 | 0.68× | 0.23× | 0.51× |
| q19 | 0.151 | 0.220 | 0.15 | 0.37 | 0.69× | 1.01× | 0.41× |
| q20 | 0.129 | 0.170 | 0.14 | 0.34 | 0.76× | 0.92× | 0.38× |
| q21 | 0.259 | 0.410 | 0.43 | 0.82 | 0.63× | 0.60× | 0.32× |
| q22 | 0.068 | 0.140 | 0.10 | 0.19 | 0.49× | 0.68× | 0.36× |
| **total** | **3.097** | **4.03** | **4.180** | **8.510** | **0.77×** | **0.74×** | **0.36×** |

## Scale 100

qdb re-run 2026-12-06 in SQL mode at scale 100, one run per query on the
Apple M5 Pro, using the decimal Parquet dataset (`decimal/pq100`).

All 22 queries completed with status `OK`; no failures. Runner-reported totals:
processing **26.306 s**, CPU **431.557 s**. Compilation is excluded from processing:
planning **0.358 s**, kernel build **0.081 s**, JIT **6.017 s**.
The runner rounds cumulative totals to milliseconds after each query.
The DuckDB column is still the 2026-08-22 run.
DataFusion complete-run totals: 65.210 and 62.680 s.
ClickHouse complete-run total: 360.240 s.

| Query | qdb (s) | DuckDB (s) | DataFusion (s) | ClickHouse (s) | qdb ÷ DuckDB | qdb ÷ DataFusion | qdb ÷ ClickHouse |
| --- | --- | --- | --- | --- | --- | --- | --- |
| q1 | 1.316 | 2.200 | 1.65 | 3.30 | 0.60× | 0.80× | 0.40× |
| q2 | 0.480 | 0.420 | 0.56 | 0.77 | 1.14× | 0.86× | 0.62× |
| q3 | 1.256 | 1.390 | 1.19 | 30.18 | 0.90× | 1.06× | 0.04× |
| q4 | 0.922 | 0.930 | 0.59 | 1.10 | 0.99× | 1.56× | 0.84× |
| q5 | 1.261 | 1.450 | 1.87 | 54.38 | 0.87× | 0.67× | 0.02× |
| q6 | 0.595 | 0.870 | 0.65 | 1.43 | 0.68× | 0.92× | 0.42× |
| q7 | 1.703 | 1.350 | 3.08 | 4.05 | 1.26× | 0.55× | 0.42× |
| q8 | 1.196 | 1.570 | 1.68 | 110.26 | 0.76× | 0.71× | 0.01× |
| q9 | 2.626 | 3.090 | 3.23 | 120.44 | 0.85× | 0.81× | 0.02× |
| q10 | 1.826 | 1.770 | 1.74 | 3.88 | 1.03× | 1.05× | 0.47× |
| q11 | 0.268 | 0.260 | 0.42 | 0.65 | 1.03× | 0.64× | 0.41× |
| q12 | 1.085 | 1.090 | 0.92 | 3.42 | 1.00× | 1.18× | 0.32× |
| q13 | 1.529 | 2.190 | 1.75 | 3.02 | 0.70× | 0.87× | 0.51× |
| q14 | 0.736 | 1.130 | 0.78 | 1.66 | 0.65× | 0.94× | 0.44× |
| q15 | 0.738 | 1.080 | 0.71 | 3.07 | 0.68× | 1.04× | 0.24× |
| q16 | 0.455 | 0.460 | 0.41 | 0.52 | 0.99× | 1.11× | 0.88× |
| q17 | 0.976 | 1.280 | 3.76 | 2.14 | 0.76× | 0.26× | 0.46× |
| q18 | 1.325 | 2.300 | 29.72 | 1.93 | 0.58× | 0.04× | 0.69× |
| q19 | 1.325 | 1.610 | 1.00 | 2.85 | 0.82× | 1.32× | 0.46× |
| q20 | 0.842 | 1.160 | 1.15 | 1.86 | 0.73× | 0.73× | 0.45× |
| q21 | 3.266 | 3.890 | 5.46 | 8.74 | 0.84× | 0.60× | 0.37× |
| q22 | 0.580 | 0.610 | 0.36 | 0.59 | 0.95× | 1.61× | 0.98× |
| **total** | **26.306** | **32.10** | **62.680** | **360.240** | **0.82×** | **0.42×** | **0.07×** |

## Distributed runs (4 nodes)

Distributed runs on a 4-node cluster were made on 2026-11-14 at scales 10 and
100. They are separate from the single-machine results above and are not
included in the benchmark index summary.

### Cluster

- **Hardware:** 4 × Hetzner Cloud CCX13 (2 dedicated vCPU, 8 GB RAM, about
  75 GB usable local disk each), location fsn1, private network between the
  nodes (MTU 1450), image ubuntu-26.04.
- **CPU and OS:** AMD EPYC Milan (`lscpu`: `AMD EPYC-Milan Processor`). The
  2 vCPU are one core with 2 SMT threads, with 512 KiB L2 and 32 MiB L3; no
  AVX-512. Ubuntu 26.04.1 LTS, kernel 7.0.0-30-generic. The CPU model was not
  recorded during the runs. These values come from another CCX13 created in
  fsn1 on 2026-11-15; Hetzner places CCX servers on either Milan or Genoa
  hosts.
- **Data:** TPC-H Parquet with decimals stored as INT64 (the decimal datasets),
  a full copy on every node.
- **qdb:** `qdbd` from master `b54159d0`, Debian packages 0.5.1-22 from
  Actions run 43645114019, one 4-node cluster, network poller epoll
  (`--net:poller=epoll`). Queries are the `benchmark/tpch` templates with
  Q11 FRACTION = 0.0001/SF (#621). qdb runs the original TPC-H SQL.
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

All 22 queries completed on both systems. 21 of 22 qdb answers match DuckDB
on the same Parquet and queries; q17 differs in the last printed digit
(decimal quotient scale #405 and truncation #623).

| Query | qdb (s) | ClickHouse (s) | qdb ÷ ClickHouse |
| --- | --- | --- | --- |
| q1 | 0.863 | 0.335 | 2.58× |
| q2\* | 0.227 | 0.421 | 0.54× |
| q3 | 0.654 | 4.601 | 0.14× |
| q4\* | 0.430 | 0.521 | 0.83× |
| q5 | 0.884 | 1.657 | 0.53× |
| q6 | 0.201 | 0.143 | 1.41× |
| q7 | 0.634 | 0.973 | 0.65× |
| q8 | 0.576 | 1.235 | 0.47× |
| q9 | 1.425 | 23.279 | 0.06× |
| q10 | 1.470 | 1.554 | 0.95× |
| q11 | 0.140 | 0.175 | 0.80× |
| q12 | 0.679 | 0.180 | 3.77× |
| q13 | 1.069 | 1.363 | 0.78× |
| q14 | 0.323 | 0.168 | 1.92× |
| q15 | 0.246 | 0.424 | 0.58× |
| q16 | 0.445 | 0.277 | 1.61× |
| q17\* | 0.606 | 0.933 | 0.65× |
| q18 | 0.940 | 4.489 | 0.21× |
| q19 | 0.950 | 0.341 | 2.79× |
| q20\* | 0.377 | 0.431 | 0.87× |
| q21\* | 1.468 | 2.382 | 0.62× |
| q22\* | 0.265 | 0.226 | 1.17× |
| **total** | **14.87** | **46.11** | **0.32×** |

\* Decorrelated rewrite for ClickHouse; qdb runs the original SQL.

### Scale 100

No answer check was made at scale 100. Peak memory: `qdbd` about 4 GB per
node, `clickhouse-server` 5.8-6.3 GB RSS per node. Loading into MergeTree took
282 s, plus 80 s for `OPTIMIZE TABLE ... FINAL`; both are excluded from the
times.

| Query | qdb (s) | ClickHouse (s) | qdb ÷ ClickHouse |
| --- | --- | --- | --- |
| q1 | 8.401 | 3.234 | 2.60× |
| q2\* | 2.153 | 5.110 | 0.42× |
| q3 | 6.999 | 67.810 | 0.10× |
| q4\* | 4.605 | 7.908 | 0.58× |
| q5 | 17.994 | 16.768 | 1.07× |
| q6 | 1.905 | 1.406 | 1.35× |
| q7 | 8.204 | 29.908 | 0.27× |
| q8 | 6.104 | 13.575 | 0.45× |
| q9 | 15.840 | `MEMORY_LIMIT_EXCEEDED`† | — |
| q10 | 13.591 | 55.289 | 0.25× |
| q11 | 1.312 | 2.004 | 0.65× |
| q12 | 6.483 | 2.072 | 3.13× |
| q13 | 13.787 | 46.637 | 0.30× |
| q14 | 2.824 | 1.872 | 1.51× |
| q15 | 2.635 | 2.705 | 0.97× |
| q16 | 3.093 | 3.437 | 0.90× |
| q17\* | 5.279 | 18.793 | 0.28× |
| q18 | 11.334 | `MEMORY_LIMIT_EXCEEDED`† | — |
| q19 | 9.034 | 3.611 | 2.50× |
| q20\* | 3.795 | 4.322 | 0.88× |
| q21\* | 18.309 | 90.729 | 0.20× |
| q22\* | 3.041 | 3.895 | 0.78× |
| **total, 20 queries completed by both** | **139.55** | **381.08** | **0.37×** |

\* Decorrelated rewrite for ClickHouse; qdb runs the original SQL.

† ClickHouse failed with `MEMORY_LIMIT_EXCEEDED` (server limit 5.71 GiB, 90% of
RAM). For q9 the cold run passed in 81.2 s and all 3 hot runs failed; q18
failed in all runs. The totals cover the 20 queries both systems completed;
qdb over all 22 queries: 166.72 s.

## Distributed runs, TPDE (1, 2 and 4 × CCX53)

Runs on 1, 2 and 4 Hetzner CCX53 nodes were made on 2026-11-27 and 2026-11-28
at scale 100, qdb only. They are separate from the single-machine results above
and are not included in the benchmark index summary.

### Cluster

- **Hardware:** Hetzner Cloud CCX53 (32 dedicated vCPU, 128 GB RAM), location
  fsn1, private network between the nodes, image ubuntu-26.04 (kernel
  7.0.0-44). The same stand ran 4 nodes, then 2 (nodes 3 and 4 removed), then
  1. The CPU model was not recorded.
- **Data:** TPC-H SF100 Parquet with decimals stored as INT64 (the decimal
  datasets), a full copy on every node.
- **qdb:** `qdbd` from master `e559e317`, Debian packages 0.5.1-38 from
  Actions run 46073444784, flags `--kernel:backend=tpde --net:io_threads=2`
  (kernels built by TPDE, two network I/O threads). The plan width is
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
100): all equal, except that on 1 and 2 nodes q11 returns ties in a different
order. Peak `qdbd` RSS per node: 13.3 GiB on 1 node, 11.3 GiB on 2, 10.6 GiB
on 4.

| Query | 1 node (s) | 2 nodes (s) | 4 nodes (s) | 1 node ÷ 4 nodes |
| --- | --- | --- | --- | --- |
| q1 | 10.581 | 5.373 | 2.727 | 3.88× |
| q2 | 1.166 | 0.859 | 0.681 | 1.71× |
| q3 | 3.215 | 4.055 | 2.717 | 1.18× |
| q4 | 2.311 | 1.823 | 1.426 | 1.62× |
| q5 | 5.668 | 7.808 | 4.755 | 1.19× |
| q6 | 1.346 | 0.702 | 0.365 | 3.69× |
| q7 | 3.147 | 1.809 | 1.048 | 3.00× |
| q8 | 1.979 | 1.314 | 1.028 | 1.93× |
| q9 | 6.309 | 4.178 | 3.061 | 2.06× |
| q10 | 3.761 | 5.463 | 4.093 | 0.92× |
| q11 | 0.508 | 0.374 | 0.262 | 1.94× |
| q12 | 2.674 | 1.455 | 1.985 | 1.35× |
| q13 | 8.899 | 4.598 | 2.315 | 3.84× |
| q14 | 1.280 | 0.887 | 0.476 | 2.69× |
| q15 | 1.926 | 1.196 | 0.655 | 2.94× |
| q16 | 1.303 | 1.048 | 0.731 | 1.78× |
| q17 | 1.746 | 0.952 | 0.616 | 2.83× |
| q18 | 5.241 | 6.203 | 3.351 | 1.56× |
| q19 | 5.691 | 3.014 | 1.688 | 3.37× |
| q20 | 1.376 | 0.817 | 0.663 | 2.08× |
| q21 | 9.825 | 6.779 | 4.481 | 2.19× |
| q22 | 1.532 | 1.177 | 1.050 | 1.46× |
| **total** | **81.48** | **61.88** | **40.18** | **2.03×** |
