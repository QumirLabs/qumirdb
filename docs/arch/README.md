# Architecture

## Documentation scope

Keep only fundamental documentation of the engine's architecture and algorithms
in this directory: the query pipeline, scheduler, logical and physical plans,
optimizer runs and pass ordering, kernels, runtime ABI, ownership, and the core
join and aggregation algorithms.

Explain the design decisions, invariants, and trade-offs. Link to the papers,
articles, and books that informed an algorithm or design. Explain how the engine
applies or adapts those ideas.

These pages are for human readers. Explain fundamental concepts without
requiring a source-code tour. AI slop, repetitive filler, exhaustive source
links, and detailed inventories of classes, functions, or fields are not
acceptable here; implementation details belong in the project wiki.

For each architectural change, assess whether it substantially changes the
engine's model. Update these pages for substantial changes; document minor
implementation changes in the wiki. A new optimization, pass, or algorithm
must always be mentioned here, with its purpose and role in the pipeline.

Project-specific guides and local implementation details belong in the project
wiki: test infrastructure, suite and fixture formats, and troubleshooting.
Build and run instructions belong in [docs/building.md](../building.md).
Benchmark reports belong in [docs/benchmarks](../benchmarks/README.md), with
separate pages for each benchmark.

## Query pipeline

SQL → logical plan → typed rewrite passes → physical task graph and kernels
→ compilation → scheduled execution.

1. **Build** — SQL AST → initial typed operator tree with bound column names,
   including aggregate rewrites and supported subquery decorrelation.
   [logical_plan_build.md](logical_plan_build.md), [decorrelation.md](decorrelation.md).
2. **AssignSourceAliases / QualifyColumns / AnnotateTypes** — resolve column
   ownership and schemas; re-annotate after structural rewrites.
   **CoerceStringLiterals** turns a quoted literal compared with or cast to a
   DATE into its DATE constant.
   **AlignSetOpBranches** gives every branch of a `UNION ALL` the column names and
   types of the union, before a condition can move into a branch.
   **SimplifyOuterJoins** then narrows LEFT/RIGHT/FULL joins to weaker types
   under predicates that reject NULL-extended rows.
3. **FlattenInnerJoins** (with CBO), **SimplifySelfEquality**,
   **FuseAggregates**, then **PushDownPredicates** — expose join regions, read
   a plan once for several scalar aggregates, and filter the leaf inputs.
4. **EstimateStats / ReorderJoins** — choose a cost-based connected join tree,
   or use the greedy fallback when CBO cannot apply.
   [join_reorder.md](join_reorder.md).
5. **ExtractEquiJoins / PushDownSemiJoins** — place keys, residuals, and safe
   existence filters. [predicate_pushdown.md](predicate_pushdown.md).
6. **PushDownLimits / ApplyTopSort / AlignSetOpBranches / ApplyColumnPruning** —
   bound work, make a branch column nullable where the column of its `UNION ALL`
   is, and establish output demand.
   **RewriteOuterJoinAsAnti** runs after pruning; a successful rewrite repeats
   typing, semi pushdown, and pruning before the final estimate.
7. **CTE optimization** — push common consumer predicates, propagate demand,
   apply late materialization, choose inlining versus shared reuse, and then
   aggregate an input of a join before the join
   ([optimizations.md](optimizations.md#34-applyeageraggregation)).
   [late_materialization.md](late_materialization.md).
8. **AttachRowGroupPredicates / AttachRuntimeFilters** — attach conservative
   scan and join-filter hints after plan restructuring.
   **DropIdentityProjections** then removes the projections that pass their
   input on unchanged.
9. **Lower / compile** — select scan lanes and exchanges, generate kernels,
   and finalize their code.
   [scheduler_runtime.md](scheduler_runtime.md),
   [kernel-compilation-phases.md](kernel-compilation-phases.md).
10. **Split / execute** — in `qdbd`, cut the task graph into one fragment per
    compute actor, then schedule the tasks of each fragment.
    [scheduler_runtime.md](scheduler_runtime.md#border-for-a-distributed-scheduler),
    [distributed_placement.md](distributed_placement.md).

Engine settings come from one validated config: an ini file and
`--section:key=value` overrides checked against a single table of known
sections and keys. A mistyped key or value is an error, never a silent default.

- [Optimizations](optimizations.md) - every rewrite in one place: build-time,
  pipeline passes, the CTE phase and the execution-time ones, each with a
  minimal query and the plan before and after.

Detailed algorithm docs:

- [Logical plan build](logical_plan_build.md) - SQL AST → naive operator tree:
  FROM/WHERE/SELECT/GROUP BY/HAVING mapping, aggregate-argument materialization,
  global-aggregate and `count(distinct)` rewrites, shared CTE definitions and reuse, derived-table
  aliases.
- [Join reorder](join_reorder.md) - rewriting cross-join chains into a connected
  order using CBO or the greedy fallback, with filter equalities available to each chain.
- [Predicate pushdown](predicate_pushdown.md) - equi-key extraction via
  equivalence classes, per-side predicate pushdown, disjunction factoring and
  derived side filters, outer-join residual handling.
- [Decorrelation](decorrelation.md) - EXISTS/IN → semi/anti joins; scalar
  subqueries → broadcast join (uncorrelated) or group-by + LEFT join
  (correlated, Apply elimination).

Physical execution:

- [Scan parallelism](scan_parallelism.md) - automatic per-source scan sizing,
  join fan-in, and explicit limits.
- [Aggregation](aggregation.md) - aggregation planning, generated Qumir AST,
  generic Oz kernels, type-specific hash injection, runtime ABI and memory.
- [Join](join.md) - supported join forms, adaptive symmetric/probe-only hash
  join scheduling, kernel split, residual predicates, and runtime lifetime.
- [Scheduler runtime](scheduler_runtime.md) - scheduled physical graph, task
  nodes, connections, compiled kernels, lowering patterns, and JS/WASM runtime
  boundary.
- [Late materialization](late_materialization.md) - narrow Parquet scans, row
  locators, lookup tasks, and safety rules.
- [Distributed placement](distributed_placement.md) - node selection, actor creation,
  and ownership of allocation failures.
- [Dispatch](dispatch.md) - stage kernels, the driver that calls them, and who
  owns batches and state.
- [Streaming](streaming.md) - stream tables, HOP windows, event-time
  watermarks, late and duplicate rows, and the progress of a streamed answer.
- [String values](string_values.md) - borrowed/owned string representations for
  filtering and aggregation, including dual lookup/storage key types. SQL
  strings read from dictionary-encoded Parquet columns are `DictString` by
  default (`scan:dictionary_strings`).
- [SQL expression pseudo-calls](sql_pseudo_calls.md) - call-shaped parser and
  typing markers for `IN`, concatenation, and SQL NULL semantics.
