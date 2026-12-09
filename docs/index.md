# QumirDB

A compiled SQL engine for Parquet: columnar, distributed, and it runs in the
browser too.

[Try it at db.qumir.dev →](https://db.qumir.dev)
[GitHub →](https://github.com/QumirLabs/qumirdb)

- **Compiled.** Each query's expressions and operators become machine code
  (LLVM JIT, or the experimental TPDE) before any data is read.
- **Columnar.** Parquet readers feed column batches to the compiled kernels.
- **Distributed.** One `qdbd` per node. A query is compiled once, and rows
  stream between the nodes.
- **In the browser.** The same kernels run as WebAssembly over datasets
  stored in the browser (OPFS).

[How it works →](how-it-works.md)

## About the author

Alexey Ozeritskiy ([GitHub](https://github.com/resetius),
[LinkedIn](https://www.linkedin.com/in/alexey-ozeritskiy)). At Yandex he built
Distributed Query (DQ), the distributed query engine for YQL. DQ is now part of
[YDB](https://ydb.tech) and [YTsaurus](https://ytsaurus.tech).

## Use cases

Where QumirDB fits today.

| Use case | Why QumirDB |
|---|---|
| Ad-hoc analytics over Parquet files | Queries the files where they are, no load step |
| Exploration in the browser | Data in OPFS, WebAssembly, no server round trip per row |
| SQL with custom Rust logic | Rust UDF bitcode is inlined into the compiled query |
| Analytics on a small cluster | `qdbd` compiles once and streams rows between nodes |
| Teaching and research on query compilation | The workbench shows the plans and the oz-lang kernels of each node |

## What already works

All 22 TPC-H, 99 TPC-DS and 43 ClickBench queries run.
[Benchmarks →](benchmarks/README.md)

- [**Cost-based join order**](arch/join_reorder.md): the cheapest join tree
  from row counts and distinct counts.
- [**Decorrelation**](arch/decorrelation.md): `EXISTS`/`IN` become semi and
  anti joins, scalar subqueries become joins.
- [**Pushdown and pruning**](arch/predicate_pushdown.md): filters move to the
  scans; Parquet min/max statistics skip row groups.
- [**Runtime join filters**](arch/join.md): the build side's keys filter the
  probe side.
- [**Late materialization**](arch/late_materialization.md): with a small
  `LIMIT`, wide columns are read only for the result rows.
- [**Parallel execution**](arch/scheduler_runtime.md): scan splitting, hash
  shuffles, adaptive hash joins.
- [**Distributed execution**](how-it-works.md#distributed-execution): TPC-H
  and TPC-DS on a 4-node `qdbd` cluster.
- [**Browser workbench**](how-it-works.md#in-the-browser): plans, oz-lang
  kernels, and runs on the server or in the browser.
- [**Rust UDF modules**](how-it-works.md#user-defined-functions):
  `CREATE MODULE`, then call the functions from SQL.

[Architecture →](arch/README.md)

## Roadmap

These are plans, not features yet.

### Next

- Queries over object storage such as S3
- Streaming
- Hybrid execution that mixes the WebAssembly, TPDE and LLVM tiers

In progress: dictionary-encoded strings
([#862](https://github.com/QumirLabs/qumirdb/pull/862)), filters inside the
Parquet scan ([#468](https://github.com/QumirLabs/qumirdb/pull/468)) and a
general decorrelation pipeline
([#350](https://github.com/QumirLabs/qumirdb/pull/350)).

### Later

- Storage
- HTAP: transactions and analytics over the same data

## Learn more

- [How it works](how-it-works.md): how a query runs, compilation targets,
  cluster, browser, UDFs.
- [Project principles](principles.md): what guides the design.
- [Architecture](arch/README.md): the planner, scheduler, joins and
  aggregation.
- [Building and running](building.md): build, CLI, workbench.
- [Benchmarks](benchmarks/README.md): results and method.
