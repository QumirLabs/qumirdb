# Scheduler Runtime Architecture

This document describes the current scheduled physical runtime: how physical
operators lower into task nodes, which connections move batches between nodes,
and which compiled kernels each node uses. It is meant as a quick map for
evaluating whether a JavaScript runtime can drive the same graph while keeping
the kernels compiled in C++/WASM.

## Runtime Layers

```mermaid
flowchart TD
    Plan[Physical operator tree]
    Lowerer[TSchedulerGraphLowerer]
    Graph[TTaskGraph: task nodes + edges]
    Exec[TSchedulerExecutor]
    Single[TSingleThreadedScheduler]
    Threaded[TThreadedScheduler]
    Conn[IConnection lanes]
    Kernels[Compiled kernels]

    Plan --> Lowerer --> Graph --> Exec
    Exec --> Single
    Exec --> Threaded
    Graph --> Conn
    Graph --> Kernels
```

The lowerer turns a typed physical operator tree into a graph of small runtime
tasks. Tasks own C++ state and call shared `*Code` objects. Connections are the
only data transport between tasks; they carry `TRowSet` batches and finish
signals.

Prepared code is immutable and can serve several tasks. Configuration that
depends on one task's lifetime belongs to its mutable state and is applied
before scheduling starts; it must not be captured by the shared code object.

Tasks on the workers do not read column types: lowering gives each task what
it needs to know about its columns as plain data, and a graph spec carries no
types.

The scheduler itself does not know SQL semantics. It only executes task nodes
and reschedules their neighbors when a task returns `OK`, `NEED_DATA`,
`BLOCKED_OUTPUT`, or `FINISHED`.

The threaded scheduler does not start threads of its own. It runs a graph on
N workers that it takes from a pool owned by the process: the CLI's `main`, or
the runtime resources of a qdbd node. A run takes idle threads first and starts
new ones when none is idle, so it never waits for threads that another query
holds. Queries that wait for each other across nodes therefore cannot deadlock
on a full pool. A run ends when each of its workers has left the graph and is
back in the pool. Idle threads above a cap exit, and the pool joins the rest at
process exit.

## Task State Machines

### Execution context and allocation ownership

Each worker owns its own execution context. A task that resumes on another
worker selects the same allocation slot; the slot belongs to the task rather
than to the thread.

With the VM kernel backend, the worker context also owns lazy interpreter
instances over shared prepared bytecode. Interpreter registers and stack stay
with the worker; operator progress and allocated buffers stay with the task.
Moving a task therefore requires neither moving a VM instance nor recompiling
its kernels.

The scheduler passes the context at the task execution boundary. A scoped pin
sets a thread-local borrowed pointer for the duration of that invocation and
restores its previous value on return or exception. Nested execution restores
the outer context and heap. Processors and kernel dispatch closures do not
retain a worker context. This scoped bridge lets native kernel externs find
the active allocation domain without passing a worker parameter through every
processor, port, and callback.

The scheduler never executes the same task concurrently, so its heap's list of
live allocations has one writer. Allocation headers contain their owner and
intrusive list links; tracking uses neither a pointer map nor an extra
allocation for each record. Tracking adds no lock to local allocation and free.
A free from another task reads the allocation's original owner and sends the
block to that owner's MPSC return queue with an atomic push. The owner drains
this queue when pinned, when allocating, and before unpinning.

Small blocks come from `malloc`. Blocks of 64 KiB and more come from the
worker's block cache: segregated free lists, four size classes per power of two
(Wilson et al., [Dynamic storage allocation: a survey and critical
review](https://doi.org/10.1007/3-540-60368-9_19), 1995). A freed large block
goes to the list of its class instead of back to the system: unmapping it would
hold the address-space lock for writing and stall the page faults of every
other worker. The next allocation of that class on the worker, by any task,
takes it again. This covers the tables a stage destroys at its end, the slots a
rehash leaves, and the buffers of a released rowset.

The cache belongs to the worker, not to the task: tasks of the next stage run on
the same workers and reuse what the previous stage freed, while a task's own
freelist would keep blocks the task never needs again. Only the worker's thread
touches its cache, so it takes no lock. A block always goes to the cache of the
thread that frees it: its own task frees it directly, another task sends it
through the owner's return queue and the owner's worker collects it, and a
rowset buffer goes to the worker that releases the rowset. A free outside a
task returns the block to the system. Every large block is allocated at the
full size of its class, so any cache can take it. Reused memory is not cleared:
like `malloc`, the allocator promises no contents, and kernels initialize what
they read.

The caches of a run keep at most half of physical memory, split evenly among
its workers. A miss first returns the worker's retained blocks of other
classes, the largest first, so what a worker keeps turns into what it needs
instead of adding to the footprint. The caches end with the run, so a process
keeps no freed blocks between queries.

Materialized rowsets use a faster ownership transfer. Before publishing a
rowset, the producer detaches every buffer in its owners list from the task
heap. The rowset becomes the sole owner of those buffers. Its final release
can free them on any thread, including after query teardown, without consulting
the original task or its return queue. Shuffle and spool views retain the
underlying rowset through the existing reference-counting protocol.

Normal kernel frees still reclaim memory during processing, and aggregate
finalization still releases its table. The heap reclaims allocations left by
cancellation or incomplete processing at teardown. Processor destructors release
C++ resources and retained batches; generated kernels have no teardown operation.
Raw native kernel callers establish a heap scope or manage allocations explicitly.
Standalone processors establish a scope over their own heap when
there is no scheduler context. The tracker covers `qdb_alloc` allocations;
ordinary C++ resources retain their own RAII ownership.

The browser allocator similarly owns unfinished query allocations. Join dispatch
allocations are scoped to the operator state, so finishing a join can release
its buffers while downstream stages continue. Materialized output batches are
allocated outside that scope and retain their own owners lists. Query teardown
reclaims any allocations left after task and connection cleanup. Working kernel
frees, including aggregate finalization and scratch resizing, remain part of
normal processing on both targets.

Every task exposes one scheduler method:

```text
Execute() -> OK | NEED_DATA | BLOCKED_OUTPUT | FINISHED | WAITING
```

The scheduler owns only the ready/reschedule protocol. The task owns the local
state machine and returns:

| Result | Meaning | Scheduler reaction |
|---|---|---|
| `OK` | The task made progress and may have more work immediately. | Schedule the same task and the downstream tasks whose lane holds rows. |
| `NEED_DATA` | The task cannot proceed until an input produces or finishes. | Schedule upstream tasks. |
| `BLOCKED_OUTPUT` | The task has output but the downstream queue is full. | Schedule the downstream tasks whose lane holds rows. |
| `FINISHED` | The task is done and has signalled output finish if it has output. | Mark done and schedule downstream tasks. |
| `WAITING` | The task waits for an event: rows or a confirm from another fragment, a spool append, or a producer's finish. | Park it: only the event schedules it again, not the data or demand of its neighbours. |

### Single-threaded One-to-one Subset

If the exported graph is restricted to single-threaded execution and
`TOneToOneConnection`, the scheduler-side machines shrink to a direct
producer/consumer loop:

```text
while root not finished:
    run scheduled task
    task fetches from its one input lane
    task pushes to its one output lane
```

In that subset, no JS runtime support is needed for `TGatherConnection`,
`TBroadcastConnection`, worker queues, atomics, or partition lane fan-out.
The remaining work is exactly the operator processor machines above: either
implement them in JS over exported `TRowSet` memory, or expose each processor
as a WASM node adapter with `push/finish/next/destroy`.

## Connections

| Connection | Cardinality | Fetch behavior | Used for | Cost model |
|---|---:|---|---|---|
| `TOneToOneConnection` | N -> N | destination `i` reads source `i` | normal streaming edges, single-lane blocking input, single-lane final output | Cheapest connection; preserves partitioning. |
| `TGatherConnection` | N -> 1 | one destination round-robins over source lanes until all finish | global blocking operators, final output with multiple lanes, scalar side gather, CTE producer completion | Serializes lanes; useful only when semantics require one consumer. |
| `TBroadcastConnection` | 1 -> N | every destination receives a shared copy | cross join scalar side, late lookup locators, CTE publication | Sends a shared copy to each destination lane. |

Every connection is made of bounded rowset queues plus finish state. The graph
stores edges with `(connection, srcLane, dstLane)` so diagnostics can print the
same logical connection between multiple task pairs.

A producer wakes the consumer of a lane only while that lane holds a rowset or
its finish. A consumer that has emptied its lane has nothing to do there, and
the producer's next push wakes it again. A hash shuffle that pushes to a few of
its lanes, or blocks on one full lane, therefore does not run the consumers of
its other lanes; those would only ask for data again and wake the shuffle back.

## Compiled Kernels

A hash kernel writes `hashes[i]` only for rows in `TRowSet::Selection`. The slot
of an unselected row holds whatever the caller put there, so it is not a hash.
Every reader of `TRowSet::Hash` or of a hash kernel's output checks the
selection first: the shuffle when it routes and gathers rows, the runtime filter
kernel when it builds and probes, and the join and aggregate kernels that take a
precomputed hash. A selection only shrinks on the way downstream, so a row that
is still selected always has its hash.

A computed project evaluates every row of its batch, also the rows the selection
has dropped, but SQL computes the select list only over the rows that WHERE
keeps. A runtime error of a dropped row (an integer `abs` overflow, a value
that does not fit its DECIMAL precision) therefore must not fail the query, and
the project defers row errors. While its kernel runs, a runtime function that
fails on a row records the failure in the worker's execution context and returns
a placeholder instead of throwing. When a call has recorded a failure, the
project evaluates only the selected rows again, now raising errors: a failing
row raises its own error exactly when it reaches the output. A batch without
failures costs one flag check. A filter evaluates only the rows its input
selects and raises the errors of its own predicate; one conjunct of the
predicate does not guard another, since SQL leaves the order in which a
condition's parts are evaluated open.

The important ownership split is:

| Layer | Owns | Does not own |
|---|---|---|
| Compiled kernel | row-level/vector-level computation over `TRowSet` ABI and caller buffers | scheduling, queues, graph state, scan/sink lifetime |
| Task code | call order, `TRowSet` retention/release, processor transitions | thread scheduling and ready queue policy |
| Connection | rowset transport and finish propagation | SQL semantics |
| Scheduler | choosing which task runs next | rowset interpretation and kernel internals |

## Common Graph Shapes

### Streaming unary pipeline

```mermaid
flowchart LR
    S0[Source lane 0] --> C0[one-to-one]
    C0 --> F0[Filter lane 0]
    F0 --> C1[one-to-one]
    C1 --> P0[Project lane 0]
    P0 --> Out[final one-to-one or gather]
```

The scheduler dispatches tasks, but filter/project semantics live in
`TUnaryCode`. A JS runtime would need to implement this task and connection
protocol; the filter/project computation can stay in WASM kernels.

### Grouped aggregate without local reduction

```mermaid
flowchart LR
    S0[Input lane 0] --> I0[one-to-one]
    S1[Input lane 1] --> I1[one-to-one]
    I0 --> H0[HashShuffleTask 0]
    I1 --> H1[HashShuffleTask 1]
    H0 --> HS[hash-shuffle]
    H1 --> HS
    HS --> A0[Aggregate partition 0]
    HS --> A1[Aggregate partition 1]
    A0 --> Parent[parent connection]
    A1 --> Parent
```

The shuffle computes hashes first, then either emits selection-view rowsets or
materializes accumulated rows when batching crosses the configured thresholds.
The byte threshold also bounds the full visible input payload referenced by
each destination buffer. A sparse selection can retain far more input than its
selected output contains; counting only output would pin scan batches until
EOF. References shared across destinations are charged conservatively. A single
input at the retention limit is copied when its view selects only part of the
input, so a downstream blocking operator does not inherit the large owner.
Dense single-input batches can remain views. One oversized input can exceed
the threshold. Queued dense views keep their input alive until consumed.
Pending output is drained before reading another input,
so backpressure does not grow the buffered set. This bounds visible references,
not opaque source allocations or process RSS.
Aggregate tasks own separate hash table state; compiled aggregate kernels are
shared.

### Grouped aggregate with local reduction

```mermaid
flowchart LR
    I0[Input lane 0] --> P0[Partial aggregate 0]
    I1[Input lane 1] --> P1[Partial aggregate 1]
    P0 --> HS[repartition by group keys]
    P1 --> HS
    HS --> F0[Final aggregate partition 0]
    HS --> F1[Final aggregate partition 1]
    F0 --> Parent[parent connection]
    F1 --> Parent
```

The scheduler selects this plan when the input has at least 1,048,576 rows and
the keys with statistics do not estimate fewer than 8x fewer groups than rows;
when no key has statistics the partial phase judges its reduction at run time
([aggregation.md](aggregation.md#adaptive-partial-phase)). Each partial
lane builds local groups before it sends rows to the exchange. The final phase
merges partial states. It changes `count` to `sum`. It keeps `sum`, `min`, and
`max` as they are. All lanes in one phase use the same compiled code object.

The executable plan marks the stages as `partial` and `final`.

### Partitioned equi-join

```mermaid
flowchart LR
    L[Left lanes] --> LI[one-to-one]
    R[Right lanes] --> RI[one-to-one]
    LI --> LH[Left hash shuffle tasks]
    RI --> RH[Right hash shuffle tasks]
    LH --> LHS[left hash-shuffle]
    RH --> RHS[right hash-shuffle]
    LHS --> J0[Join partition 0]
    RHS --> J0
    LHS --> J1[Join partition 1]
    RHS --> J1
    J0 --> O[parent lanes]
    J1 --> O
```

Each join partition owns its own `TInnerJoinProcessor`, two hash tables and row
stores. The compiled join kernels are shared between partition states.

### Partitioned sort / top-sort

```mermaid
flowchart LR
    I0[Input lane 0] --> S0[Local sort/top-sort 0]
    I1[Input lane 1] --> S1[Local sort/top-sort 1]
    S0 --> R0[run 0]
    S1 --> R1[run 1]
    R0 --> M[MergeTask]
    R1 --> M
    M --> L[optional final limit for top-sort]
    L --> O[parent output]
```

Merge is currently a C++ processor over sorted row-id runs. The radix sort
kernel accelerates local sorting when all keys are supported.

### Materialized CTE

```mermaid
flowchart LR
    D0[Definition lane 0] --> W0[cte-producer 0]
    D1[Definition lane 1] --> W1[cte-producer 1]
    W0 --> S[(spool segments)]
    W1 --> S
    W0 -. finish .-> P[cte-publish]
    W1 -. finish .-> P
    P -. finish .-> A0[ref A lane 0]
    P -. finish .-> A1[ref A lane 1]
    P -. finish .-> B0[ref B lane 0]
    P -. finish .-> B1[ref B lane 1]
    S --> A0
    S --> A1
    S --> B0
    S --> B1
```

A definition shared by several references is written once into a spool and read
by every reference. Segment `l` belongs to lane `l` of each reference: the
graph holding that lane reads it. Producer lane `i` deals the batches of
definition lane `i` over the segments in turn, starting at segment `i`, so the
consumer lanes get equal shares however skewed the definition's lanes are.
There is no gather. The spool has no capacity limit: a producer never waits for
a consumer, so two references feeding the same join cannot deadlock.

Completion connections carry finish signals only. Each producer lane finishes
its lane of a gather when its input ends. The `cte-publish` task runs once all of
them have finished: it seals the spool and finishes a broadcast with one lane
per consumer lane. The release/acquire order of these finish flags makes every
segment visible to the consumers, and the spool is immutable from then on.

Each reference has as many lanes as the definition, which is the parallelism an
inlined copy would have. Its lanes share one cursor over their segments and
claim the next batch from it, in the manner of morsel-driven scheduling ([Leis
et al., "Morsel-Driven Parallelism", SIGMOD 2014](https://doi.org/10.1145/2588555.2610507)):
every batch reaches exactly one lane of the reference, and an idle lane takes
the batches a busy one has not started. A lane emits views of the spooled
batches. The spool is owned jointly by the producer lanes, the publish task, the
read state of each reference and every emitted view; each drops its share when
it is done, so the rows are released once the last consumer lane has finished
and the last view downstream is released.

The spool is still a pipeline breaker: no reference starts before the whole
definition is written, while inlined copies run concurrently and can receive
their own pushed filters. `ChooseCteReuse` weighs recomputation against spool
traffic only.

## JavaScript/WASM Runtime Boundary

The current graph is already close to a portable dispatcher model: graph
topology, task kind, connection kind, lane ids, and kernel handles are explicit.
The remaining C++ coupling is mostly in task state and rowset lifetime helpers.

### Border for a distributed scheduler

The task graph is the physical plan for worker placement. The browser exec plan
hides route tasks, so it is not the worker placement plan. A distributed
scheduler can use these steps:

1. Put source, unary, and partial aggregate task groups on workers.
2. Read the partition count from the destination lane count.
3. Assign destination lanes to workers.
4. Send `TRowSet` batches over a network connection with the same
   push/fetch/finish rules.
5. Run final aggregate task groups. Each partition has its own state.

`BuildAggregateCombineOperator` creates the final aggregate. This rule does not
belong to a scheduler. The exec plan also has `Single`, `Partial`, and `Final`
aggregate phases. A distributed scheduler still needs a wire format, flow
control, error recovery, and a placement policy. It does not need to find the
aggregate keys again or change a single aggregate after worker placement.

Runtime join filters use a query-scoped id in the logical join. For a join with
an emitted filter, `LowerPlanToGraph` uses hash-shuffle tasks to build and apply
it, including when there is only one lane and no partition redistribution. It
asks an `IRuntimeFilterBindingFactory` for separate producer and probe endpoints.
The default local factory binds both to one `TRuntimeFilter`. A producer hands
off a value-only `TRuntimeFilterPartial`
containing exact hashes or a 64-byte blocked Bloom fragment. Exact sets are
used up to 16K distinct hashes; larger contributions switch to Bloom. Partials
merge into one partial that stands for all their producers, and a filter
publishes once its partials cover every producer. Consumer tasks wait for
publication before reading rows. When a split puts build lanes and consumers in
different fragments, the filter crosses them as explicit sink and source tasks
in the task graph, like rowsets. Every worker must
use the same join-key hash representation for filter publication and probing.

Locally, each producer moves its contribution into a separate slot at input
EOF, before waiting for buffered shuffle output to drain. The last producer
merges the contributions and publishes immutable filter data with a release
store; probes acquire it before reading. No merger mutex is needed. One Bloom
fragment supplies the result's storage, and the other fragments are OR-ed into
it. Exact hashes are counted in a hash set only up to the first distinct one
over the exact limit; then every hash goes to the Bloom filter. That is one
pass over the hashes instead of the eight scatter passes of a radix sort, in
memory bounded by the limit (a set of at most 2 x (limit + 1) slots, 576 KiB)
instead of 24 bytes per received hash. Bloom sizes are powers of two so both
scalar and vector probes use a block mask instead of division.

Each probe task owns its counters, selection scratch buffers, and weak-Bloom
pause policy. Worker migration does not move this state between tasks. Aggregate
instrumentation snapshots are read only after execution stops. Before allocating
a mask or computing filter hashes, a task checks whether the filter is ready and active.
An inactive filter passes the batch through. Source-computed hashes share the
source rowset's lifetime through shuffle views; materialized shuffle batches
gather their existing hashes alongside the columns.

Every operation on filter contents runs in the `runtime-filter` kernel
(`qdb/kernel/join/runtime_filter.oz`): key accumulation and deduplication, the
exact table, Bloom insertion, merging and probing. It compiles with the query
kernels when the first join with a filter is lowered. The query's
`TRuntimeContext` holds it and is passed to the binding factory, so a filter
cannot be created without it.

The kernel has four entry points, each called once per batch: `rf_build` adds
a batch to a producer's contribution, `rf_publish` merges the contributions,
`rf_probe` tests a batch, and `rf_merge` ORs one Bloom fragment into another
when partials merge into one. They work on state structs that point to storage
provided by C++. `rf_build` returns early when it needs storage it was not
given, such as the Bloom words on overflow, and continues from the same row.
`TRuntimeFilter` keeps the buffers, producer completion, publication, counters
and the pause policy. Bloom probes of fewer than 8192 selected rows are scalar;
larger batches use the vector probe, which first packs the selected hashes so
that every vector lane carries a live row.

`AttachRuntimeFilters` estimates how many probe rows the filter can reject from
the build and probe key NDVs. It compares saved shuffle and join work with the
cost of building and probing the filter, including a penalty when attaching the
filter forces a build-first join below the usual 10:1 asymmetry threshold.
Approximate NDVs, including products of column NDVs for composite keys, get a
safety margin; missing NDVs or a nonpositive estimated benefit leave the join
unfiltered. These work weights are heuristics and need
calibration against representative queries before relying on them for precise
latency predictions.
