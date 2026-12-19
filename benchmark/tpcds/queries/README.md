# TPC-DS benchmark queries

`run_tpcds.sh` runs the SQL queries in [`sql/`](sql/) via `qdb --sql`.

Unlike the TPC-H harness there is **no templating**: the query files carry
concrete literals (dates, filter values) and are run as-is. Tables are referenced
by bare name and resolved by `qdb --data <dir>` to `<dir>/<table>.parquet`.

`sql/` holds the queries as dsqgen renders them at scale 1. dsqgen scales some
parameters with the data, so [`sf10/`](sf10/) and [`sf100/`](sf100/) hold the
queries whose text changes at that scale. `run_tpcds.sh` uses `sf<N>/<name>.sql`
at scale N if it exists, else `sql/<name>.sql`. All files were rendered with
dsqgen 4.0.0 and its default seed, one template at a time. For example, q9 at scale 100:

```sh
dsqgen -directory query_templates -template query9.tpl -dialect netezza \
       -distributions tpcds.idx -scale 100 -filter -quiet y
```

The `nightly-tpc` workflow runs these queries on SF1 and compares the results with DuckDB.

## Usage

```sh
# base_dir holds pq1/, pq10/, pq100/ subdirs of parquet files
./run_tpcds.sh /path/to/tpcds            # all discovered scales
./run_tpcds.sh /path/to/tpcds 1          # scale factor 1 only
./run_tpcds.sh /path/to/tpcds 1 6,19,42  # a subset of queries
./run_tpcds.sh /path/to/tpcds 1 14       # all split parts for q14
./run_tpcds.sh /path/to/tpcds 1 14_1     # one split query part

# threaded execution
QDB_ARGS='--scheduler:mode=threaded --scheduler:workers=4' ./run_tpcds.sh /path/to/tpcds 1
```

Per-query timing and status print to stdout; full qdb output goes to
`$OUT_DIR/tpcds_sql_sf<N>.log` (default `OUT_DIR=./results`).

Many queries still fail — at the parser, planner, or kernel-compilation stage.
See `../../../tpcds.md` for the current coverage breakdown.
