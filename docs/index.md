# QumirDB

QumirDB is a compiled, analytical, columnar, distributed query engine. It runs
SQL over Parquet files.

Before it reads any data, QumirDB compiles the query's expressions and
operators into code made for this query and its column types. It generates
this code in [oz-lang](https://github.com/QumirLabs/qumir/blob/master/docs/arch/core-lang.md),
the kernel language of [Qumir](https://qumir.dev). Qumir builds it into machine
code with the LLVM JIT or the experimental TPDE backend, or into WebAssembly.

The same engine runs in three places:

- **Natively.** The `qdb` command line tool runs SQL over a directory of
  Parquet files on all cores.
- **On a cluster.** Run one `qdbd` daemon per node. The node that gets a query
  plans and compiles it once, then sends a part of the task graph and the
  compiled code to each node. Rows stream between the nodes.
- **In the browser.** The workbench compiles the query to WebAssembly and runs
  it over datasets stored in the browser (OPFS).

User-defined functions come as Rust modules. Their LLVM bitcode joins the
query's code before optimization, so LLVM can inline them into the query loop.

Try it in the workbench at **[db.qumir.dev](https://db.qumir.dev)**. The source
code is on **[GitHub](https://github.com/QumirLabs/qumirdb)**.

## About the author

QumirDB is written by Alexey Ozeritskiy
([GitHub](https://github.com/resetius),
[LinkedIn](https://www.linkedin.com/in/alexey-ozeritskiy)). At Yandex he built
Distributed Query (DQ), the distributed query engine for YQL. DQ is now part of
[YDB](https://ydb.tech) and [YTsaurus](https://ytsaurus.tech).

## What already works

- **SQL coverage.** All 22 TPC-H queries, all 99 TPC-DS queries and all 43
  ClickBench queries run. This includes outer, semi and anti joins, correlated
  subqueries, CTEs, window functions and grouping sets. See the
  [benchmarks](benchmarks/README.md) for results and method.
- **Cost-based join ordering.** A search over connected parts of the join graph
  picks the cheapest join tree. Without statistics, a greedy order is used.
  ([Join reorder](arch/join_reorder.md))
- **Decorrelation.** `EXISTS` and `IN` subqueries become semi and anti joins.
  Scalar subqueries become joins. ([Decorrelation](arch/decorrelation.md))
- **Pushdown and pruning.** Predicates move down to the scans, unused columns
  are not read, and Parquet min/max statistics skip row groups.
  ([Optimizations](arch/optimizations.md))
- **Runtime join filters.** The build side of a hash join publishes its keys as
  an exact set or a Bloom filter. The probe side drops rows that cannot match.
  ([Join](arch/join.md))
- **Late materialization.** With a small `LIMIT`, the scan reads only the
  filter and sort columns first. It fetches the other columns for the result
  rows only. ([Late materialization](arch/late_materialization.md))
- **Distributed execution.** The TPC-H and TPC-DS queries also run on a
  4-node `qdbd` cluster.
- **Browser workbench.** Write SQL, look at the logical and physical plans, and
  run the query on the server or in the browser over OPFS datasets. The
  browser engine is single-threaded and skips some native optimizations.
- **Rust UDF modules.** `CREATE MODULE ... LANGUAGE rust`, then call its
  functions from SQL. A Rust struct can return several columns.

## Use cases

- **Ad-hoc analytics over Parquet files.** Query the files where they are,
  without a load step.
- **Interactive exploration in the browser.** Data stays in OPFS, and the
  query runs as WebAssembly, with no server round trip per row.
- **SQL and your own Rust code in one compiled query.** SQL keeps scans, joins
  and grouping; Rust keeps logic that SQL cannot express well.
- **Distributed analytics on a small cluster** with `qdbd`.
- **Teaching and research on query compilation.** The workbench shows the
  plans and the generated code of each node (Qumir AST and IR, LLVM IR). The
  [architecture docs](arch/README.md) explain the algorithms and cite the
  papers behind them.

## What we want next

These are plans, not features yet:

- **Queries over object storage** such as S3.
- **Streaming.**
- **Hybrid execution** that mixes the WebAssembly, TPDE and LLVM tiers.

Work already in progress:

- **Dictionary-encoded strings.** Keep Parquet dictionary codes through
  filters, projections and aggregates, and decode them late
  ([#862](https://github.com/QumirLabs/qumirdb/pull/862),
  [#884](https://github.com/QumirLabs/qumirdb/pull/884)).
- **Filters inside the Parquet scan.** Check filters and runtime join filters
  while scanning, and read the other columns only for the rows that pass
  ([#468](https://github.com/QumirLabs/qumirdb/pull/468),
  [#472](https://github.com/QumirLabs/qumirdb/pull/472)).
- **A general decorrelation pipeline** for correlated subqueries
  ([#350](https://github.com/QumirLabs/qumirdb/pull/350)).

Second priority: storage and HTAP (transactions and analytics over the same
data).

## How a query runs

1. The SQL parser builds a SQL AST.
2. Planning turns it into a logical plan of relational operators and turns
   subqueries into joins.
3. Optimizer passes rewrite the plan. They push predicates down, choose the
   join order, prune columns and attach row-group and runtime filters.
4. Physical lowering builds a graph of tasks and their connections. It also
   generates the kernels the tasks call, as Qumir ASTs (oz-lang).
5. Qumir and LLVM compile all kernels of the query into one module: native
   code, or WebAssembly for the browser.
6. The scheduler runs the tasks. Parquet readers supply column batches, and
   the compiled kernels do the work. On a cluster, each node runs its part of
   the graph.

The [architecture docs](arch/README.md) describe each step.

## Try it, build it

- Open the workbench at [db.qumir.dev](https://db.qumir.dev), pick a dataset,
  write SQL and press Explain or Run.
- Build and run QumirDB yourself: [Building and running](building.md).
- Compare it with other engines: [Benchmarks](benchmarks/README.md).

## Project principles

1. **A database at the forefront of the field.** Beauty, clarity and coherence
   of code and architecture come first.
2. **All computation in oz-lang**, through a pipeline compiled by the JIT.
3. **A pipeline split into operators and tasks**, the base for execution across
   threads, processes and nodes.
4. **Complex analytical queries**: joins of many tables, complex join
   conditions and correlated subqueries.
5. **Speed throughout query processing**: planning, compilation and execution,
   confirmed by measurements.

The full text is in the [README](../README.md#project-principles).
