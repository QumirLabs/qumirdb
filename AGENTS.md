# Working on QumirDB

QumirDB is an analytical SQL engine for Parquet, built on Qumir's compiler and
runtime. The [project principles](README.md) guide design and
implementation decisions. Follow the user's task instructions when choosing
scope, validation, and publication steps.

## Project principles

### 1. Modern database design, beautiful code and architecture

Aim for a database at the forefront of the field. Understand the relevant
database ideas and choose coherent abstractions, clear contracts, and precise
names. Beauty, clarity, and architectural coherence are the highest priority.
Solve the underlying design problem rather than accumulating special cases.

Keep changes focused and understandable. Explain design decisions and their
trade-offs. Performance improvements must preserve the quality of the code and
architecture; a benchmark win alone does not settle a design decision.

### 2. Computation in oz-lang through a compiled pipeline

Express operator computation in oz-lang and generate it through the common
kernel pipeline. C++ handles planning, I/O, scheduling, and resource ownership.
Keep new row processing, predicate evaluation, hashing, joins, aggregation, and
sorting computation in the generated kernels.

Preserve the common compilation path for native and browser execution. Integrate
user-defined computation through the existing compiled-module mechanism. Avoid
duplicating operator algorithms in host code or introducing a separate execution
engine for a particular target.

### 3. Operators and tasks form the execution boundaries

The pipeline is split into operators and schedulable tasks so work can eventually
be distributed across processes and nodes. Make data exchange, readiness,
dependencies, and ownership explicit. Kernel fusion must preserve these logical
execution boundaries.

Pass all other per-thread state through an explicit context. The only `thread_local`
is the scoped execution-context pin, set by `TTaskExecutionGuard` in `ExecuteTask`
and by `TKernelHeapScope` for standalone processors ([execution context](docs/arch/scheduler_runtime.md#execution-context-and-allocation-ownership)).

Keep task progress in task/operator state. Keep prepared code and mutable
execution state separate, with clear lifetimes. A task may resume on a different worker.

### 4. Complex analytical queries are central

Treat joins across many tables, outer/semi/anti joins, residual conditions, and
correlated subqueries as core workloads. Preserve SQL semantics through rewrites:
NULL behavior, duplicate rows, unmatched outer rows, empty inputs, and aggregate
results matter as much as plan shape.

Use focused cases that exercise the affected semantics. Where execution is
enabled, check results alongside plans: successful planning alone cannot detect
an execution bug. Keep optimizer rules general enough to serve real analytical
queries rather than one benchmark query.

### 5. Speed throughout query processing

Optimize planning, compilation, and execution. Measure the stage that changed
before claiming a speedup. Distinguish preparation/JIT time from processing time
and CPU time; a warm dependency cache still leaves query-specific compilation.

Compare equivalent builds, datasets, query parameters, scheduler settings, and
cache conditions. Preserve individual runs and disclose the aggregation method.
Distinguish native runs from sandbox runs. Prefer optimizations with a clear
algorithmic explanation and measured benefit.

## Code style and repository layout

Read and follow the [Qumir code style](externals/qumir/docs/arch/codestyle.md).
It defines naming, braces, formatting, include order, comments, and error handling.
Use C++23, the `N`/`T`/`I`/`E` naming prefixes, and explicit ownership. Write code
comments in English and explain why a decision exists. Avoid unrelated formatting
changes.

The main areas are:

- `qdb/lang/sql/`, `qdb/plan/`: SQL parsing, logical plans, optimizer passes, and costs.
- `qdb/kernel/`, `qdb/modules/`: generated kernels, oz-lang implementations, and
  runtime bindings.
- `qdb/exec/`, `qdb/scheduler/`: operator state, tasks, connections, and execution.
- `qdb/io/`: Parquet and other input/output infrastructure.
- `bin/`: CLI and plan export; `service/`: web workbench.
- `qdbd/`: distributed-execution library (actors, messages, transport); the `qdbd`
  executable lives in `bin/`. It depends on
  the single-node engine in `qdb/`, never the other way around.
- `test/`: unit tests and SQL regression suites; `benchmark/`: benchmark runners.
- `externals/qumir/`, `externals/coroio/`: Git submodules. Compiler/VM changes
  belong in Qumir; record their commits and update the QDB submodule pin.

### Errors
- An error in a user's query (parse, bind, type, unsupported construct, bad data at run time)
  is an `NQumir::TError`, with a location when there is one. Planning and compilation pass it
  as `std::expected<T, TError>` (`std::unexpected`).
- APIs return `std::expected`. Do not add output `std::string* error` parameters.
- A broken internal invariant is a bug: `std::logic_error` (or `assert` on hot paths),
  never a user-facing error.
- A failure of a resource or the environment (allocation, a kernel reporting failure, OS or Arrow I/O,
  corrupt bytes from a cache or a peer) stays `std::runtime_error`: it is neither a query error nor a bug.
- Do not add new `std::runtime_error` / `std::invalid_argument` for user-facing errors;
  existing ones are converted directory by directory.

### Source map for agents

Use this map to locate implementation details. Keep source-file inventories here
or in the wiki; architectural chapters should explain the algorithms themselves.

| Area | Starting points |
|---|---|
| Logical operators and schemas | `qdb/plan/ops/` |
| SQL-to-plan construction and decorrelation | `qdb/plan/build.cpp` |
| Optimizer order and CTE decisions | `qdb/plan/pipeline.cpp`, `qdb/plan/passes/cte_reuse.cpp` |
| Join ordering, DPccp, and estimates | `qdb/plan/passes/join_order.cpp`, `qdb/plan/passes/cbo/dpccp.cpp`, `qdb/plan/passes/estimate_stats.cpp` |
| Predicate placement and join keys | `qdb/plan/passes/equijoin.cpp` |
| Physical task lowering and parallel aggregation | `qdb/scheduler/lowering/plan_lowerer.cpp`, `qdb/exec/planner_helpers.cpp` |
| Task protocol, graphs, connections, scheduling | `qdb/scheduler/task.h`, `qdb/scheduler/channel.h`, `qdb/scheduler/graph.h`, `qdb/scheduler/connection.h`, `qdb/scheduler/impl/threaded_scheduler.cpp` |
| Kernel specifications, generation, finalization | `qdb/kernel/spec.h`, `qdb/kernel/compiler.cpp`, `qdb/kernel/finalize.cpp` |
| Aggregate key types and generated reducers | `qdb/kernel/aggregate_key.cpp`, `qdb/kernel/gen.cpp`, `qdb/kernel/lib.cpp` |
| Join keys and generated matching/materialization | `qdb/kernel/join_key.cpp`, `qdb/kernel/join_gen.cpp` |
| Generic oz-lang algorithms | `qdb/kernel/aggregation/`, `qdb/kernel/join/`, `qdb/kernel/sort/` |
| Operator state and lifetimes | `qdb/kernel/state/`, `qdb/exec/sort_exec.cpp` |
| Column values and runtime ABI | `qdb/io/rowset.h`, `qdb/kernel/column_value.cpp`, `qdb/modules/qumirdb.cpp`, `qdb/modules/qumirdb_runtime.cpp` |
| Runtime filters | `qdb/plan/passes/runtime_filters.cpp`, `qdb/exec/runtime_filter.cpp`, `qdb/kernel/join/runtime_filter.oz` |
| Parquet scans and late lookup | `qdb/io/parquet/source.cpp`, `qdb/io/parquet/row_reader.cpp`, `qdb/plan/passes/late_materialization.cpp` |
| Execution-plan export and browser dispatch | `qdb/exec/plan_builder.cpp`, `bin/plan_export.cpp`, `service/static/` |
| Regression tests and focused operator tests | `test/test_reg.cpp`, `test/test_aggregate.cpp`, `test/test_join_kernel.cpp` |

## Building and running qdb

Use [docs/building.md](docs/building.md) for dependencies and full build/service
instructions. A development build with tests is:

```sh
git submodule update --init --recursive
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DQDB_BUILD_TESTS=ON
cmake --build build --target qdb test_reg -j 6
```

CMake compiles through ccache automatically when it is installed (turn it off
with `-DQDB_USE_CCACHE=OFF`; an explicit `CMAKE_*_COMPILER_LAUNCHER` wins). To
share one cache across worktrees, put this in `ccache.conf` (`ccache -sv` shows
its path):

```ini
base_dir = /path/to/workspace-root
hash_dir = false
sloppiness = include_file_ctime,include_file_mtime,time_macros
max_size = 40G
```

With `hash_dir = false` the debug info of a cache hit names the worktree that
compiled the object first.

SQL table names resolve to `<table>.parquet` in the data directory. Enable the
persistent JIT cache for normal execution runs with `--jit:cache_dir`. Run a SQL
file with phase timings:

```sh
./build/bin/qdb --sql --data /path/to/parquet -i query.sql --timing \
  --jit:cache_dir="$PWD/build/jit-cache"
```

Rebuild after editing an oz library, even though `qdb` reads it from the source
tree: the build computes the fingerprint that separates the objects of different
sources in the cache. After a run without the rebuild delete the cache: it holds
the new code under the old fingerprint.

Omit `-i` for the interactive SQL prompt; terminate statements with `;`. Use
`EXPLAIN` in SQL to inspect the optimized plan. For execution diagnostics use
`--verbose`, which prints the effective settings, and, when needed,
`--queue:debug_counters=true`.

Engine settings are never command-line flags of their own. They come from one
validated ini config: the built-in defaults, then `$XDG_CONFIG_HOME/qdb/qdb.ini`
(else `~/.config/qdb/qdb.ini`), then `--config <path>`, then `--section:key=value`
arguments. An unknown section or key and a bad value fail at once and list the
accepted ones. `qdb --help` lists every section and key. A new setting is one
line next to its field in `qdb/scheduler/settings/engine_settings.cpp`, and a new row in
the wiki page "Settings-reference".

Scheduler selection is explicit when comparing performance:

```sh
./build/bin/qdb --sql --data /path/to/parquet -i query.sql --scheduler:mode=single
./build/bin/qdb --sql --data /path/to/parquet -i query.sql \
  --scheduler:mode=threaded --scheduler:workers=4 --scan:max_tasks=4
```

Use `--format console`, `--format '<escape>csv'`, or `--format null` as appropriate,
and keep the same output mode in comparisons. Use the benchmark runners to render
TPC-H templates with their scale parameters:

```sh
QDB_ARGS="--jit:cache_dir=$PWD/build/jit-cache" \
  OUT_DIR="$PWD/build/results/tpch" \
  bash benchmark/tpch/run_tpch.sh /path/to/tpch 100
QDB_ARGS="--jit:cache_dir=$PWD/build/jit-cache" OUT_DIR="$PWD/build/results/tpcds" \
  bash benchmark/tpcds/run_tpcds.sh /path/to/tpcds 10
```

Runner base directories contain `pq100/` or `pq10/`. Set `QDB_BIN` to a saved
binary, `QDB_ARGS` to matching scheduler options, and separate `OUT_DIR` values
for each run. Use the same build configuration for baseline and candidate.

Run checks appropriate to the change and the user's instructions. Examples:

```sh
ctest --test-dir build -R '^test_reg_[0-9]$' -j 4 --output-on-failure
./build/test/test_reg test/regtest --gtest_filter='RegQuery.correlated_aggregate_*'
```

`test_reg` enables its persistent JIT cache automatically; `--jit:cache_dir=<path>`
overrides its location. Run settings are arguments, never environment variables:
the runner's own `--timing` and `--trace-fixtures`, and the engine settings of the
same config as `qdb`, as `--config <path>` and `--section:key=value` (for example
`--join:table=symmetric`, `--optimizer:dump_passes=true`, `--memory:allocator=system`).
`test_reg` does not read the default config file, so a run does not depend on the
home directory. An unknown key or value fails at once and lists the accepted ones.
`ctest` passes the CMake variable `QDB_JIT_CACHE_DIR` as `--jit:cache_dir=`, and
`-DQDB_TEST_REG_VARIANTS=ON` adds `test_reg_symmetric_join`, the full suite over the
symmetric join table, `test_reg_row_aggregate`, the full suite with
`--aggregate:table=row`, and `test_reg_cascade_global`, the full suite with
`--aggregate:cascade_global=true`. Use `--canonize` only for understood, intended expectation
changes, then review the golden diff and check the affected cases again. Do not
canonize away an unexplained failure. Documentation-only edits need text/link
checks, not an engine rebuild or benchmark.

## Documentation structure

| Location | Purpose |
|---|---|
| [README.md](README.md) | Project introduction, principles, and entry points |
| [docs/arch/](docs/arch/README.md) | Fundamental architecture and algorithms for human readers |
| [docs/building.md](docs/building.md) | Build requirements and ordinary build/run instructions |
| [docs/benchmarks/](docs/benchmarks/README.md) | Benchmark methodology and results, organized by benchmark |
| [Project wiki](https://github.com/QumirLabs/qumirdb/wiki) | Detailed implementation explanations, local workflows, configuration, test infrastructure, troubleshooting, and operational notes |
| GitHub issues and PRs | Work plans, progress, review, and validation evidence |

Wiki navigation belongs in the wiki. Do not turn the repository README or the
architecture index into a wiki page index. Existing document placement is not a
reason to add new content in the wrong location.

### What belongs in docs/arch

Write fundamental knowledge about how the engine works: the query pipeline,
logical/physical plans, optimizer passes and their ordering, scheduling and data
flow, compilation, joins, aggregation, and ownership contracts. Explain the
ideas, invariants, design decisions, and trade-offs so a human can understand
them without opening the source code.

AI slop is unacceptable. Remove generic filler, repetitive explanations,
marketing claims, invented design rationale, and sprawling generated inventories.
Each paragraph should teach a concrete, durable architectural idea. Use a small
diagram, SQL example, or before/after plan only when it helps explain that idea.

References to research papers, articles, books, and other literature are welcome
and encouraged. Cite the actual source of an algorithm or design, explain the
relevant idea, and describe how QDB applies or adapts it. Verify references and
their claims.

Do not write exhaustive tours of source files, classes, methods, signatures,
fields, or line numbers here. Do not retell a patch or paste detailed traces and
large plan dumps into an architectural chapter. Detailed source-linked
walkthroughs, exact formats/layouts, debugging recipes, and implementation
specifics belong in the project wiki.

### Documentation decisions for a change

Before finishing a change or PR, assess its architectural significance. Judge
the conceptual change, not the number of modified lines.

- A substantial change to the execution model, component responsibilities,
  scheduling, data flow, ownership, or optimizer organization requires an update
  to the relevant `docs/arch` explanation.
- A **new optimization, pass, or algorithm must be mentioned in docs/arch**, even
  if its implementation is small. Explain its purpose, applicability, semantic
  guarantees, and place in the pipeline. Update
  [optimizations.md](docs/arch/optimizations.md) where applicable; add a separate
  chapter only if the concept needs one.
- A small implementation change or local behavior change belongs in the wiki.
  Renames, small refactors, and debugging details do not justify expanding an
  architectural chapter. Update the relevant wiki page when those details are
  worth retaining.
- Benchmark measurements belong in the appropriate `docs/benchmarks` page.
  Reproduction details and local troubleshooting belong in the wiki.

Keep fundamental architectural descriptions concise and readable. Updating
`docs/arch` is not a requirement to document every implementation detail there.

## Delegated agent work

A coordinating agent may hand routine work to sub-agents. Use the cheapest model
that does the job well: a fast model for reviews of small PRs, bug verification,
filing issues, and rebases; the strongest model for design work such as new
operators, optimizer passes, unnesting, and non-trivial kernel changes. Give one
agent a queue of related items in a single worktree with a warm build instead of
starting a fresh worktree and full build per item.

The roles and their procedures are in [agents/](agents/): bug fixer, reviewer,
verifier, and rebaser.

Commits are authored by the human the work is done for. Never commit as a bot or
AI identity and never add `Co-authored-by` trailers or "Generated with" lines;
`externals/qumir/tools/check_commits.py` rejects them.
