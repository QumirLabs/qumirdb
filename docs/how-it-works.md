# How QumirDB works

QumirDB compiles the query's expressions and operator computations into
machine code or WebAssembly before processing data. An expression interpreter
evaluates a query through an expression tree or a sequence of opcodes, even
when it processes column batches and uses optimized SIMD routines. QumirDB
generates code specialized for the query's expressions and types, which LLVM
can optimize together.

The compilation layer comes from [Qumir](https://github.com/QumirLabs/qumir).
QumirDB generates kernels as Qumir ASTs; **oz-lang** is the S-expression
textual representation of that AST. Qumir lowers the generated computation
through its own SSA IR to LLVM. The same kernel generation path supports
native execution and WebAssembly execution over browser datasets.

## How a query runs

```text
SQL → logical plan → typed rewrite passes → physical task graph and kernels
    → compilation → scheduled execution
```

1. The SQL parser builds a **SQL AST** that describes the query's syntax.
2. Logical planning resolves tables and columns and turns the query into
   relational operators such as scans, joins, and aggregates. Supported
   subqueries are decorrelated here ([decorrelation](arch/decorrelation.md)).
3. Optimizer passes rewrite that plan: they push down predicates, choose join
   order, remove unused columns, and attach Parquet row-group pruning
   conditions and runtime join filters ([optimizations](arch/optimizations.md)).
4. Physical lowering builds a graph of executable tasks and the connections
   that carry data between them. It also generates the kernels those tasks
   will call, as Qumir ASTs.
5. Qumir and LLVM compile the kernels into one module for the query: native
   machine code, or WebAssembly for the browser
   ([kernel compilation](arch/kernel-compilation-phases.md)).
6. At execution time, the scheduler runs the tasks, Parquet readers supply
   column batches, and compiled kernels perform the query's computations
   ([scheduled execution](arch/scheduler_runtime.md)).

Compiling the kernels together preserves the graph's data dependencies and task
state. Every stage of the plan is one kernel behind a fixed ABI: `create`
builds the stage's state and `execute` takes at most one input batch and fills
at most one output batch, so the scheduler never looks into a stage
(`qdb/kernel/abi.h`, [dispatch](arch/dispatch.md)). The [architecture docs](arch/README.md) describe
the passes in order.

## Compilation targets

Operators emit the same oz-lang programs for every target; the target is
selected after generation.

| Target | Status | Notes |
|---|---|---|
| LLVM JIT | default | native machine code; a persistent JIT object cache can reuse objects |
| TPDE | experimental, `QDB_ENABLE_TPDE` builds | the same finalizer and runner, native code from the TPDE backend of Qumir |
| Qumir VM | experimental | runs the generated computation through the interpreter |
| WebAssembly | browser | one query-level wasm64 module; wasm32 for browsers without Memory64 |

## Distributed execution

`qdbd` is the QumirDB daemon: run one per node. The node that gets a query
plans it, compiles the kernels once, splits the task graph into one fragment
per node, and sends the fragments and the compiled code to the nodes. Edges
between two fragments become sink/source pairs, and rows stream between the
nodes through them.

Within a node, the actors, their sockets, and the HTTP server run on the loops
of one thread pool, whose size is `actors:threads`. The same loops serialize
and parse the data chunks that cross the network, so there is no separate I/O
thread setting.

To try it on one machine, build `qdbd` (see [Building and running](building.md))
and point `DATA_DIR` at a directory with `<table>.parquet` files:

```bash
DATA_DIR=/path/to/parquet benchmark/cluster/cluster.sh start 2 4   # 2 nodes x 4 threads
curl --data-binary 'SELECT count(*) FROM lineitem' http://127.0.0.1:8101/api/run
benchmark/cluster/cluster.sh stop
```

Node `i` serves HTTP on port `8100 + i` and talks to other nodes on `7100 + i`.
See [distributed placement](arch/distributed_placement.md) for node selection.

## In the browser

The native path uses a JIT to build host machine code. The browser path
compiles the same fused kernel to WebAssembly. It runs against OPFS-backed
datasets, with no server round trip per row. In the
[workbench](https://db.qumir.dev) you create browser datasets by uploading
`.parquet` files, or download a dataset from the server into OPFS.

The web version runs a simplified single-threaded engine, so these native
optimizations are not applied:

- runtime join filters (build-side keys filter the probe scan);
- Parquet row-group pruning by min/max statistics;
- late materialization of wide columns;
- multi-threaded execution, scan splitting and hash shuffle.

Every SQL construct the native engine runs also runs in the web version.
One caveat: the native engine compiles regular expressions with PCRE2 and the
browser uses JavaScript's ECMAScript `RegExp`, so some patterns can behave
differently ([SQL pseudo-calls](arch/sql_pseudo_calls.md#expansion-only-calls)).

## User-defined functions

Register a Rust module with `CREATE MODULE`, then call its functions from SQL:

```sql
CREATE MODULE orbital LANGUAGE rust AS $$
#[no_mangle]
pub extern "C" fn orbit_is_neo(a: f64, e: f64) -> bool {
    a * (1.0 - e) < 1.3
}
$$;

CREATE FUNCTION orbit_is_neo(a DOUBLE, e DOUBLE) RETURNS BOOL
SET MODULE TO orbital;

SELECT designation FROM sbdb_objects
WHERE orbit_is_neo(a, e) AND e < 0.3;
```

The module's LLVM bitcode is linked with the generated query code before
optimization. LLVM can inline functions, propagate constants, and vectorize
across the SQL and user-code boundary. A Rust struct becomes multiple SQL
columns. A TEXT argument arrives as
[`StringView`](arch/string_values.md#value-types), the C struct
`{ data: *const u8, size: i64 }`. It is borrowed for the duration of the call
and is not NUL-terminated. `data` may be null when `size` is 0, so check `size`
before `slice::from_raw_parts` in Rust. Any language with an LLVM backend and a
C ABI can use the same path
([external modules](building.md#external-modules)). The
[README](../README.md#udfs-that-disappear-into-the-query) shows more examples.
