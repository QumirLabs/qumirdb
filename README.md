# QumirDB

QumirDB is a compiled SQL engine with three uses:

- **Embedded**, at several levels: SQL through the
  [query compiler](qdb/compiler/query.h), a logical plan as an
  [S-expression](benchmark/tpch/queries/sexpr/Q1.sexp) (`qdb --sexpr`), or the
  [physical task graph](docs/arch/scheduler_runtime.md) and its kernels.
- **Single node**: the `qdb` command line and the `qdb_web` server, both
  multithreaded, and the [browser workbench](https://db.qumir.dev).
- **Distributed**: [`qdbd`](#distributed-execution), one daemon per node.

It reads Parquet, the only source implemented so far; the
[`ITable`](qdb/io/table.h) and [`ISource`](qdb/io/io.h) source API lets it
read other formats. It compiles the query's computations through
[Qumir](https://github.com/QumirLabs/qumir) to machine code or WebAssembly,
and inlines [Rust UDF](#udfs-that-disappear-into-the-query) bitcode into the
query.

QumirDB follows five principles:

1. **A database at the forefront of the field.** QumirDB draws on modern
   database ideas. Beauty, clarity, and coherence of code and architecture
   are the project's highest priority.
2. **All computation in [oz-lang](https://github.com/QumirLabs/qumir/blob/master/docs/arch/core-lang.md).**
   Operator computation is expressed in oz-lang and executed through a
   pipeline compiled by the JIT.
3. **A pipeline split into operators and tasks.** Explicit execution
   boundaries and data exchange contracts provide the foundation for
   distributed execution across threads, processes, and nodes.
4. **Complex analytical queries.** The engine is designed for joins across
   many tables, complex join conditions, and correlated subqueries.
5. **Speed throughout query processing.** Optimize planning, compilation,
   and execution. Confirm improvements with measurements while preserving
   code and architecture quality.

QumirDB's [author](docs/index.md#about-the-author) built Distributed Query
(DQ), the distributed query engine for YQL at Yandex, and QumirDB builds on
their ideas. As in YQL, the logical plan and its expressions form one typed
AST with an S-expression text form (`qdb --sexpr` runs a plan written that
way), and rewrite passes alternate with type annotation. As in DQ, the
physical plan is a graph of tasks joined by connections: `qdbd` compiles it
once, splits it into one fragment per node, and runs the fragments in compute
actors that stream rows to each other.

The design rests on these papers:

- **Cost-based optimization.** Selinger, Astrahan, Chamberlin, Lorie, Price,
  [Access Path Selection in a Relational Database Management System](https://doi.org/10.1145/582095.582099),
  SIGMOD 1979: plans costed from cardinality estimates that assume
  independent predicates and uniform values.
- **Outer join simplification.** Galindo-Legaria, Rosenthal,
  [Outerjoin Simplification and Reordering for Query Optimization](https://doi.org/10.1145/244810.244812),
  ACM TODS 1997: a null-rejecting predicate turns an outer join into an
  inner join.
- **Join enumeration.** Moerkotte, Neumann,
  [Analysis of Two Existing and One New Dynamic Programming Algorithm for the Generation of Optimal Bushy Join Trees without Cross Products](https://www.vldb.org/conf/2006/p930-moerkotte.pdf),
  VLDB 2006: the join order search over pairs of connected subgraphs and
  their complements (DPccp).
- **Hash joins.** Graefe,
  [Query Evaluation Techniques for Large Databases](https://doi.org/10.1145/152610.152611),
  ACM Computing Surveys 1993: build the smaller input and stream the other;
  an outer join builds its null-supplying side.
- **Compiled pipelines.** Neumann,
  [Efficiently Compiling Efficient Query Plans for Modern Hardware](https://doi.org/10.14778/2002938.2002940),
  PVLDB 2011: the operators of a pipeline, up to its breaker, run as one
  generated kernel.
- **Morsel-driven parallelism.** Leis, Boncz, Kemper, Neumann,
  [Morsel-Driven Parallelism: A NUMA-Aware Query Evaluation Framework for the Many-Core Age](https://doi.org/10.1145/2588555.2610507),
  SIGMOD 2014: the lanes of a scan share small runs of row groups, so an
  idle lane takes work a busy one has not started.
- **Partial aggregation.** Larson,
  [Data Reduction by Partial Preaggregation](https://doi.org/10.1109/ICDE.2002.994787),
  ICDE 2002: a bounded partial table absorbs what it can and emits the rest,
  and the final phase completes the groups.
- **Data skipping.** Moerkotte,
  [Small Materialized Aggregates: A Light Weight Index Structure for Data Warehousing](https://www.vldb.org/conf/1998/p476.pdf),
  VLDB 1998: min/max statistics skip the Parquet row groups that a predicate
  or a runtime filter cannot match.
- **Sideways information passing.** Ives, Taylor,
  [Sideways Information Passing for Push-Style Query Processing](https://doi.org/10.1109/ICDE.2008.4497486),
  ICDE 2008: runtime filters carry the build side's keys to the probe side's
  scans.
- **Bloom filters.** Bloom,
  [Space/Time Trade-offs in Hash Coding with Allowable Errors](https://doi.org/10.1145/362686.362692),
  CACM 1970: a runtime filter is a Bloom filter of the build keys' hashes.
- **Blocked Bloom filters.** Lang, Neumann, Kemper, Boncz,
  [Performance-Optimal Filtering: Bloom Overtakes Cuckoo at High Throughput](https://doi.org/10.14778/3303753.3303757),
  PVLDB 2019: the register-blocked layout, where a probe is one load and one
  compare.

## Try it

Live playground: **[db.qumir.dev](https://db.qumir.dev)**. Write SQL,
inspect the logical and physical plans, and run the query natively on the
server or in your own browser.

To build and run locally, see
[docs/building.md](docs/building.md).

## How a query runs

```mermaid
flowchart TD
    SQL["SQL query"] --> Parser["SQL parser"]
    Parser --> AST["SQL AST"]
    AST --> Plan["Logical plan"]
    Plan --> Passes["Optimizer passes"]
    Passes --> Graph["Physical task graph"]
    Graph --> Kernels["Generated kernels: Qumir AST / oz-lang"]
    Kernels --> Compiler["Qumir compiler + LLVM"]
    Compiler --> Code["Native machine code or WebAssembly"]
    Code --> Execution["Scheduled execution"]
    Graph -.->|tasks and data exchange| Execution
    Parquet["Parquet data"] -->|column batches| Execution
    Execution --> Result["Query results"]
```

The SQL parser builds a **SQL AST** that describes the query's syntax.
Logical planning resolves tables and columns and turns the query into
relational operators such as scans, joins, and aggregates. Optimizer passes
rewrite that plan: they push down predicates, choose join order, remove
unused columns, and attach Parquet row-group pruning conditions.

Physical lowering builds a graph of executable tasks and the connections
that carry data between them. It also generates the kernels those tasks
will call. These kernels use the **Qumir AST**, a separate representation
for executable computation; **oz-lang** is its S-expression text form. Qumir
lowers the kernels through its own SSA IR to LLVM, and they compile into one
module for the query. An expression interpreter evaluates a query through an
expression tree or a sequence of opcodes, even when it processes column
batches and uses optimized SIMD routines. The generated code is instead
specialized for the query's expressions and types, which LLVM can optimize
together.

At execution time, the scheduler runs the tasks, Parquet readers supply
column batches, and compiled kernels perform the query's computations.
Compiling the kernels together preserves the graph's data dependencies and
task state.

See [logical planning](docs/arch/logical_plan_build.md),
[kernel compilation](docs/arch/kernel-compilation-phases.md), and
[scheduled execution](docs/arch/scheduler_runtime.md) for the design.

## Distributed execution

`qdbd` ([qdbd/](qdbd/)) is the QumirDB daemon: run one per node. The node
that gets a query plans it, compiles the kernels once, splits the task graph
into one fragment per node, and sends the fragments and the compiled code to
the nodes. Edges between two fragments become sink/source pairs, and rows
stream between the nodes through them.

```mermaid
flowchart LR
    SQL["POST /api/run"] --> Query["Query actor: plan, lower, compile"]
    Query --> Part["Partitioner: one fragment per node"]
    Part -->|fragment + kernel image| C1["Compute actor, node 1"]
    Part -->|fragment + kernel image| C2["Compute actor, node 2"]
    C1 <-->|"sink/source pairs"| C2
    C1 --> Query
```

To try it on one machine, build `qdbd` (see [docs/building.md](docs/building.md))
and point `DATA_DIR` at a directory with `<table>.parquet` files:

```bash
DATA_DIR=/path/to/parquet benchmark/cluster/cluster.sh start 2 4   # 2 nodes x 4 threads
curl --data-binary 'SELECT count(*) FROM lineitem' http://127.0.0.1:8101/api/run
benchmark/cluster/cluster.sh stop
```

Node `i` serves HTTP on port `8100 + i` and talks to other nodes on `7100 + i`.
`QDBD_BIN` picks the binary, `QDBD_ARGS` adds `qdbd` flags, and `HOSTS` runs
the nodes on several machines. The TPC-H stand
[run_tpch_cluster.sh](benchmark/cluster/run_tpch_cluster.sh) runs the 22 queries
on a cluster and compares the results with a single-process run.

## SQL, plainly

```sql
SELECT
    l_returnflag,
    l_linestatus,
    SUM(l_quantity)                       AS sum_qty,
    SUM(l_extendedprice)                  AS sum_base_price,
    SUM(l_extendedprice * (1 - l_discount)) AS sum_disc_price,
    AVG(l_discount)                       AS avg_disc,
    COUNT(*)                              AS count_order
FROM lineitem
WHERE l_shipdate <= DATE '1998-09-02'
GROUP BY l_returnflag, l_linestatus
ORDER BY l_returnflag, l_linestatus;
```

The planner applies many rewrites: join reorder, predicate pushdown, column
pruning, and Parquet row-group pruning. Each rewrite has a doc with a
minimal query and the plan before and after it, in
[docs/arch/optimizations.md](docs/arch/optimizations.md).

## UDFs that disappear into the query

Register a Rust module once, inline in SQL:

```sql
CREATE MODULE orbital LANGUAGE rust AS $$
#[no_mangle]
pub extern "C" fn orbit_is_neo(a: f64, e: f64) -> bool {
    a * (1.0 - e) < 1.3
}
$$;

CREATE FUNCTION orbit_is_neo(a DOUBLE, e DOUBLE) RETURNS BOOL
SET MODULE TO orbital;
```

Call it like any built-in function:

```sql
SELECT designation FROM sbdb_objects
WHERE orbit_is_neo(a, e) AND e < 0.3;
```

`orbit_is_neo` does not run through a function pointer call. Its Rust
bitcode joins the same LLVM module as the query kernel before optimization
starts. The compiler treats it just like SQL generated code. Without this,
a scalar call would stay inside the row loop, like this:

```llvm
%is_neo = call i1 @orbit_is_neo(double %a, double %e)
%low_e  = fcmp olt double %e, 0.3
```

After optimization, the call is gone. The code turns into a wide vector
loop instead. A test used a 32 million row, two column Parquet scan, on
one thread, on an Apple M5 Pro chip, with 20 paired runs. The kernel time
dropped from 292 ms to 108 ms. That is 2.72 times faster. Both numbers
include the Parquet scan cost.

A Rust struct becomes multiple SQL columns:

```sql
CREATE FUNCTION orbit_position(
    a DOUBLE, e DOUBLE, i DOUBLE, w DOUBLE,
    node DOUBLE, m DOUBLE, epoch DOUBLE, ts DOUBLE
) RETURNS (DOUBLE, DOUBLE, DOUBLE)
SET MODULE TO orbital;

SELECT orbit_position(a, e, i, w, node, m, epoch, ts) AS (x, y, z)
FROM unnumbered_asteroids;
```

The engine links Rust code before it runs optimization. Because of this,
the query can specialize the Rust code it calls. A mode argument can be a
constant value at query time. Then constant propagation can delete the
branch the query never uses:

```sql
CREATE FUNCTION hazard_score(diameter DOUBLE, velocity DOUBLE, mode INT)
RETURNS DOUBLE
SET MODULE TO orbital;

SELECT designation FROM sbdb_objects
WHERE hazard_score(diameter, velocity, 2) > 10;  -- 2 is a constant here
```

```rust
fn hazard_score(d: f64, v: f64, mode: i32) -> f64 {
    if mode == 2 { precise_model(d, v) } else { fast_model(d, v) }
}
```

The query around it stays a normal relational query. Joins, dates, grouping,
and aggregation stay in SQL. The domain model stays in Rust:

```sql
SELECT
    o.orbit_class,
    danger,
    COUNT(DISTINCT c.designation) AS asteroids,
    COUNT(*)                      AS approaches,
    MIN(c.dist_au)                AS closest_au,
    MAX(hazard_score(diameter, velocity, 2)) AS max_score
FROM close_approaches c
JOIN sbdb_objects o USING (designation)
LEFT JOIN sentry_virtual_impactors s USING (designation)
WHERE c.approach_date BETWEEN DATE '2026-08-13' AND DATE '2126-08-13'
  AND c.dist_au < 0.1
GROUP BY o.orbit_class, danger
ORDER BY danger DESC, o.orbit_class;
```

Parquet statistics prune row groups that do not matter, before the Rust
model runs at all. Scan tasks on separate threads feed normal columnar
batches into the fused kernels. The result is a small SQL table. It is not
a custom Rust output format.

## Why it exists

- **One optimizer, two languages.** SQL owns scans, predicate pushdown, join
  order, and grouping. Rust owns the domain logic that does not fit a query
  language: numeric models, parsers, state machines. LLVM optimizes both
  together, not one around the other.
- **Same query, two targets.** The native path uses a JIT to build host
  machine code. The browser path compiles the same fused kernel to
  WebAssembly. It runs against OPFS-backed datasets, with no server round
  trip per row.
- **Not tied to Rust.** Any language with an LLVM backend and a C ABI can use
  the same path. Rust just has no GC to fight and a small, clear boundary.
  See [external-module requirements](docs/building.md#external-modules).

## Architecture

Design notes live in [docs/arch/](docs/arch/README.md).

- [Optimizations](docs/arch/optimizations.md): every rewrite the engine does,
  with a minimal query and the plan before and after.
- [Logical plan build](docs/arch/logical_plan_build.md): SQL AST to operator
  tree, aggregate rewrites, CTEs.
- [Predicate pushdown](docs/arch/predicate_pushdown.md) and
  [join reorder](docs/arch/join_reorder.md): the two passes that decide how
  much data the scans return.
- [Aggregation](docs/arch/aggregation.md) and [join](docs/arch/join.md):
  generated kernels, hash tables, runtime ABI.
- [Scheduler runtime](docs/arch/scheduler_runtime.md) and
  [dispatch](docs/arch/dispatch.md): the physical graph, tasks and
  connections, stage kernels and their driver.
- [Late materialization](docs/arch/late_materialization.md): a narrow Parquet
  scan and late column fetches after a small `LIMIT`.
- [Kernel compilation phases](docs/arch/kernel-compilation-phases.md): how a
  plan becomes Qumir code, LLVM IR, and finally machine code or wasm.

## Repository layout

- `qdb/`: engine library. SQL/parser, logical plan, passes, kernel
  generation, execution, scheduler, parquet IO.
- `bin/`: the `qdb` command line tool and the `qdbd` daemon.
- `qdbd/`: distributed execution: actors, graph partitioner, remote tasks.
- `service/`: web server and static browser workbench.
- `test/`: C++ unit and regression tests.
- `benchmark/`: TPC-H, TPC-DS, and ClickBench query packs and runners.
- [docs/benchmarks/](docs/benchmarks/README.md): benchmark methodology and results,
  with separate pages for ClickBench, TPC-H, and TPC-DS.
- `docs/arch/`: fundamental architecture and algorithms for the planner,
  scheduler, joins, aggregation, and kernel dispatch.

QumirDB is built on [Qumir](https://qumir.dev)
([GitHub](https://github.com/QumirLabs/qumir)), the compiler and runtime
layer for generated query kernels, and on
[Coroio](https://coroio.dev) ([GitHub](https://github.com/resetius/coroio)),
the coroutine-based web service runtime.
