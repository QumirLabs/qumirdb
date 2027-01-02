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
the outer context and heap. Tasks and their code do not retain a worker context.
This scoped bridge lets native kernel externs find the active allocation domain
without passing a worker parameter through every task, port, and callback.

The scheduler never executes the same task concurrently, so its heap's list of
live allocations has one writer. Allocation headers contain their owner and
intrusive list links; tracking uses neither a pointer map nor an extra
allocation for each record. Tracking adds no lock to local allocation and free.
A free from another task reads the allocation's original owner and sends the block
to that owner's MPSC return queue with an atomic push. The owner drains this
queue when pinned, when allocating, and before unpinning.

Materialized rowsets use a faster ownership transfer. Before publishing a
rowset, the producer detaches every buffer in its owners list from the task
heap. The rowset becomes the sole owner of those buffers. Its final release
can free them on any thread, including after query teardown, without consulting
the original task or its return queue. Shuffle and spool views retain the
underlying rowset through the existing reference-counting protocol.

Normal kernel frees still reclaim memory during processing: aggregate
finalization releases its table, and a hash join on the symmetric table frees
each of its tables once nothing reads it. The heap reclaims allocations left by
cancellation or incomplete processing at teardown. Task destructors release
C++ resources and the batches a kernel still keeps; generated kernels have no
teardown operation. Raw native kernel callers establish a heap scope or manage
allocations explicitly. The tracker covers `qdb_alloc` allocations;
ordinary C++ resources retain their own RAII ownership.

The browser allocator similarly owns unfinished query allocations. Query teardown
reclaims any allocations left after task and connection cleanup. Working kernel
frees, including those of finished joins and scratch resizing, remain part of
normal processing on both targets.

Every task exposes one scheduler method:

```text
Execute() -> OK | NEED_DATA | BLOCKED_OUTPUT | FINISHED | WAITING
```

The scheduler owns only the ready/reschedule protocol. The task owns the local
state machine and returns:

| Result | Meaning | Scheduler reaction |
|---|---|---|
| `OK` | The task made progress and may have more work immediately. | Schedule the same task and the neighbours it has brought rows or room ([Connections](#connections)). |
| `NEED_DATA` | The task cannot proceed until an input produces or finishes. | Schedule the producers that have never run, those it has brought room, and the tasks behind the dependency edges it waits on. |
| `BLOCKED_OUTPUT` | The task has output but the downstream queue is full. | Schedule the neighbours it has brought rows or room. |
| `FINISHED` | The task is done and has signalled output finish if it has output. | Mark done and schedule downstream tasks. |
| `WAITING` | The task waits for an event: rows or a confirm from another fragment, a spool append, or a producer's finish. | Schedule the producers it has brought room, and park it: only the event schedules it again, not its neighbours. |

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
The browser runtime (`service/static/browser_runtime.js`) runs this subset: one
driver, `KernelTask`, calls every stage kernel ([dispatch](dispatch.md)), and the
source, limit, UNION ALL and CTE stages are small JavaScript tasks.

## Connections

| Connection | Cardinality | Fetch behavior | Used for | Cost model |
|---|---:|---|---|---|
| `TOneToOneConnection` | N -> N | destination `i` reads source `i` | normal streaming edges, single-lane blocking input, single-lane final output | Cheapest connection; preserves partitioning. |
| `TGatherConnection` | N -> 1 | one destination round-robins over source lanes until all finish | global blocking operators, final output with multiple lanes, scalar side gather, CTE producer completion | Serializes lanes; useful only when semantics require one consumer. |
| `TBroadcastConnection` | 1 -> N | every destination receives a shared copy | cross join scalar side, late lookup locators, CTE publication | Sends a shared copy to each destination lane. |

Every connection is made of bounded rowset queues plus finish state. The graph
stores edges with `(connection, srcLane, dstLane)` so diagnostics can print the
same logical connection between multiple task pairs.

A run wakes a neighbour only if it has brought it something. So tasks that cannot
move do not run each other in circles. If the inputs are finite, the rowsets bound the
number of runs, and the query ends in whatever order the workers take the ready tasks.

- **Rows.** A run wakes the consumer of a lane if it has pushed into that lane or
  finished it. A hash shuffle that pushes to a few of its lanes, or blocks on one
  full lane, does not run the consumers of its other lanes.
- **Room.** A producer that finds a lane full leaves a mark on it, and the run that
  empties a marked lane wakes the producer. A join that builds one side first lets
  the other input fill its lane and stop there.
- **Start.** Only the roots are scheduled when a query starts. A task that needs data
  wakes the producers that have never run.

A wake must not get lost when both sides of a lane act at the same time, so
whoever is about to wait looks once more. The producer sets the mark and then looks
for room again; the consumer empties the lane and then takes the mark. Whichever
comes second sees what the other did. In the same way a wake always updates the
state of the woken task, even if it is already in a ready queue: the run that
takes the task from there then sees the push. The lane holds these facts, and
`CollectWakes` (`qdb/scheduler/graph.h`) is the one rule of both native schedulers.

A consumer that finishes early closes its lanes, and a producer that waits for room
in a closed lane of a broadcast is woken to feed the others. Dependency edges, which
carry no rowsets, wake as their task decides: a runtime filter wakes its probe once,
when it is complete.

### Ready queues

The rows that a run has made are still in the cache of its core, so the threaded
scheduler lets the same worker read them. A ready task belongs to a worker if it owes
its rows or its room to that worker alone: the consumer on a one-to-one lane, a producer
that gets room, and the task itself when it has more to do. Any other task belongs to
nobody: one that gathers the rows of several producers or shares a broadcast, one that had
nothing more to do but got rows or room from another worker while it ran, one behind a
dependency edge, one that starts, and one that an event from outside wakes. The kind of the
connection decides this, not the operator.

| Ready task | Queue | Who takes it |
|---|---|---|
| belongs to a worker | one per worker | its worker, the newest task first; a worker without tasks takes the oldest one of another |
| belongs to nobody | one for all workers | any worker, the oldest task first |

The order of a worker's queue is that of work stealing (Blumofe and Leiserson, "Scheduling
Multithreaded Computations by Work Stealing", J. ACM 46(5), 1999,
[doi](https://doi.org/10.1145/324133.324234)): the newest task reads the rows made last,
and the rows of the oldest one have most likely left the cache, so little is lost when it
moves. A run queues the producers first, then the task itself, then the consumers. So the
worker goes on with the rows just made, then with those that still wait for the task, and
makes new ones last. In another order a lane that was full once would stay full, and each
row would be read only after a whole lane of newer ones was made.

While a worker sleeps, the last two change places: that worker gets the rows, and the task
stays where it is. One of the two has to move to another core then. Rows move once, but a
task would take its state along after every run, such as the hash table of a join. So the
worker of the run also leaves the shared queue, where a consumer that gathers waits, to the
other one and goes on with its own queue. No fixed order is good for both cases (Guo, Zhao,
Cave and Sarkar, "SLAW: A Scalable Locality-aware Adaptive Work-stealing Scheduler", IPDPS
2010, [doi](https://doi.org/10.1109/IPDPS.2010.5470425)).

The shared queue is an addition. A task that gathers reads the rows of all workers, so no
worker is a better place for it, and its runs are long. If one worker kept several such
tasks, they would wait for each other while the other workers run out of work. A task that
starts has no rows in any cache. In the shared queue every branch of a query starts before
one of them goes on, so a limit that one branch fills at once does not wait for the others.

A worker carries the batch it has just made down its pipeline to the end, then it looks into
the shared queue, and only then makes new rows. So its own tasks that read rows go before the
shared queue, and its sources after it. Threads that run a whole pipeline on one piece of the
input are the model of morsel-driven parallelism (Leis, Boncz, Kemper and Neumann,
"Morsel-Driven Parallelism", SIGMOD 2014, [doi](https://doi.org/10.1145/2588555.2610507)).
The run of a gathering task between two steps of the pipeline would drive the batch out of the
cache before it is read. The end of the rows takes the same way. A task may learn it in a run
that reads no rows, and the runtime filter or the join above it waits for that run.

Every ready task is taken in the end, also next to a source that never ends. New tasks line
up behind the old ones in every queue. The time of a worker is cut into slices. Each starts
with the shared queue and ends with a look at one worker's queue, at each in turn: if the
oldest task there has waited since the last look, it goes first. So all tasks that wait move
up. A source that has just run is often the oldest task of its queue, but it does not wait,
and a turn would put it before the consumer of its rows. The slice is a length of time and
not a number of runs, because a run takes from a microsecond to many milliseconds. Without
the turns a small branch of a query would wait until the large scan next to it ends, and the
joins behind that branch would then run alone. A turn has its price: that run and the next
one do not find their data in the cache (Acar, Blelloch and Blumofe, "The Data Locality of
Work Stealing", SPAA 2000, [doi](https://doi.org/10.1145/341800.341801)). The slice is long
against the time in which a core loads its cache: loading 5 MB twice at 10 GB/s is 1% of
100 ms.

No worker sleeps while a task is ready that nobody comes for. Each ready task brings a
permit, whatever its queue, and the worker that gets it goes through the queues until it has
a task. The worker of a run keeps the permit of one of the tasks that it has queued, and each
of the others wakes one worker. So a chain that gives work to one worker at a time wakes no
other.

## Compiled Kernels

A hash kernel writes `hashes[i]` only for rows in `TRowSet::Selection`. The slot
of an unselected row holds whatever the caller put there, so it is not a hash.
Every reader of `TRowSet::Hash` or of a hash kernel's output checks the
selection first: the shuffle when it routes and gathers rows, the runtime filter
kernel when it builds and probes, and the join and aggregate kernels that take a
precomputed hash. A selection only shrinks on the way downstream, so a row that
is still selected always has its hash.

Column values follow the same rule: what an unselected row holds in a column of
a `TRowSet` is not that row's value, so every reader of a column checks the
selection first.

A runtime error of a row that a filter has dropped (an integer `abs` overflow, a
value that does not fit its DECIMAL precision) does not fail the query. A
conjunct that can fail runs only for the rows the conjuncts that cannot fail
keep ([optimizations](optimizations.md#413-branch-free-filter-predicates));
beyond that, SQL leaves the order in which a condition's parts are evaluated
open.

The important ownership split is:

| Layer | Owns | Does not own |
|---|---|---|
| Compiled kernel | row-level/vector-level computation over `TRowSet` ABI and caller buffers | scheduling, queues, graph state, scan/sink lifetime |
| Task code | call order, `TRowSet` retention/release, host-side state | thread scheduling and ready queue policy |
| Connection | rowset transport and finish propagation | SQL semantics |
| Scheduler | choosing which task runs next | rowset interpretation and kernel internals |

## Common Graph Shapes

### Streaming unary pipeline

```mermaid
flowchart LR
    P0[Pipeline lane 0: source, filter, project] --> Out[final one-to-one or gather]
```

A scan lane that a pipeline reads one-to-one runs in the pipeline's task. The
scheduler dispatches tasks; what the steps of a pipeline compute is in its
kernel ([dispatch](dispatch.md)), the same one in native code and in WASM.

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

The shuffle sends each row to the output of partition `hash mod partitions`
and emits an output rowset when it reaches the configured row or byte
threshold, and at EOF. Pending output is drained before reading another input,
so backpressure does not grow the buffered set.

The rows bring their hashes along only to a consumer that reads them: a join, or an
aggregate by a string or by more than two columns. An aggregate by one or two numbers
hashes them again: a hash that comes along is eight more bytes per row to copy, to keep
in the queues and to send between nodes, whatever the key, while the work to compute it
grows with every column.

The outputs copy their rows column by column, so each of them reads all the
columns of the batch. The shuffle therefore works through a batch in portions
that stay in the cache of the core until the last output has read them; the size
of a portion follows from the width of a row and the cache of the machine. The
trade-off is that of the vector size in Boncz et al., "MonetDB/X100:
Hyper-Pipelining Query Execution"
([CIDR 2005](https://www.cidrdb.org/cidr2005/papers/P19.pdf)): a portion that
outgrows the cache is read from memory once per output, and one that holds too
few rows for each output spends its time on the calls. A portion with few
selected rows therefore takes in more of the batch. The rows of each output keep
their order.

An output rowset allocates its buffers at once for all the rows it will take,
because growing a buffer copies its rows again. Their number and the size of the
string buffers are estimated from the first rows that the rowset gets. When later
strings are longer, a buffer grows. When they are shorter, the unused room is at
most about the byte target.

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

Each join partition owns its own join state (that of the row join stage kernel
on the row table, the default; of the join stage kernel on the symmetric table).
The compiled join kernels are shared between partition states.

### Partitioned sort / top-sort

```mermaid
flowchart LR
    I0[Input lane 0] --> S0[Local sort/top-sort 0]
    I1[Input lane 1] --> S1[Local sort/top-sort 1]
    S0 --> R0[run 0]
    S1 --> R1[run 1]
    R0 --> M[Merge]
    R1 --> M
    M --> L[optional final limit for top-sort]
    L --> O[parent output]
```

The merge is a C++ task, `TProcessorTask`, over sorted row-id runs. The radix sort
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
their own pushed filters. `ChooseCteReuse` weighs recomputation, cut by the
runtime filters the inlined copies would get, against spool traffic.

## JavaScript/WASM Runtime Boundary

The current graph is already close to a portable dispatcher model: graph
topology, task kind, connection kind, lane ids, and kernel handles are explicit.
The remaining C++ coupling is mostly in task state and rowset lifetime helpers.

### Border for a distributed scheduler

The task graph is the physical plan for worker placement. The browser exec plan
hides route tasks, so it is not the worker placement plan. `qdbd` places the
graph on nodes in these steps:

1. `TPartitioner` colors the task nodes, one color per compute actor.
2. Each edge between two colors becomes a sink and a source task that carry
   `TRowSet` batches over the network under the same push/fetch/finish rules.
   A hash shuffle into one color goes through a relay. The partition count of
   a shuffle still comes from its destination lane count.
3. The Query actor serializes each color as a graph fragment and sends it with
   the query's compiled kernels to its compute actor. Each partition of a
   final aggregate has its own state.

[Distributed placement](distributed_placement.md) describes how nodes and
compute actors are chosen.

`BuildAggregateCombineOperator` creates the final aggregate. This rule does not
belong to the partitioner. The exec plan also has `Single`, `Partial`, and
`Final` aggregate phases. Placement does not find the aggregate keys again or
change a single aggregate after the cut.

Runtime join filters use a query-scoped id in the logical join. For a join with
an emitted filter, `LowerPlanToGraph` builds it from each build lane before any
exchange of the join, so the join can still keep the partitions of its inputs.
It asks an `IRuntimeFilterBindingFactory` for separate producer and probe endpoints.
The default local factory binds both to one `TRuntimeFilter`. A producer hands
off a `TRuntimeFilterPartial` with its exact hashes. Exact sets are used up to
16K distinct hashes; a larger contribution goes to the filter's Bloom filter,
one per process that all its build lanes share. Partials
merge into one partial that stands for all their producers, and a filter
publishes once its partials cover every producer. Consumer tasks wait for
publication before testing rows. When a split puts build lanes and consumers in
different fragments, the filter crosses them as explicit sink and source tasks
in the task graph, like rowsets. Every worker must
use the same join-key hash representation for filter publication and probing.

A scan that tests the filter itself reads nothing before publication, because the
filter spares it the other columns of the rejected rows. The input of a filter
task runs while the filter is built. The task tests what comes out of its input,
so a wait would run the two sides of the join one after the other. In `(SELECT k
FROM a ORDER BY v LIMIT 100) x JOIN (SELECT k, sum(w) FROM b GROUP BY k) y`, a
filter from `y` is tested above the LIMIT, so `a` is sorted while `b` is grouped.
The rows that come out before publication stay in the bounded lane to the filter
task, which then stops its producer, as any full lane does.

A scan below the filter task skips row groups by the filter's
[key range](optimizations.md#41-parquet-row-group-pruning) only in the morsels
it takes after publication. What it reads before that, it may read in vain. The
time of the build limits this work, and so does the lane when most rows reach it.
A build whose input has several batches also waits between them: while all workers
are busy, its scan may lie in the queue for a [time slice](#ready-queues) after each.

Locally, each producer moves its contribution into a separate slot at input
EOF. The last producer
merges the contributions and publishes immutable filter data with a release
store; probes acquire it before reading. No merger mutex is needed. The shared
Bloom supplies the result's storage; the Bloom words of other fragments are
OR-ed into it, and exact hashes are added. Exact hashes are counted in a hash
set only up to the first distinct one over the exact limit; then every hash
goes to the Bloom filter. That is one pass over the hashes instead of the eight
scatter passes of a radix sort, in memory bounded by the limit (a set of at
most 2 x (limit + 1) slots, 576 KiB) instead of 24 bytes per received hash.
Up to the limit the published filter is a Bloom filter of the distinct hashes,
sized from their count; over it, the shared Bloom.

Every published filter is a register-blocked Bloom filter (Lang, Neumann,
Kemper, Boncz, "Performance-Optimal Filtering: Bloom Overtakes Cuckoo at High
Throughput", PVLDB 12(5), 2019, [doi](https://doi.org/10.14778/3303753.3303757)):
a key sets six bits of one 64-bit word, chosen by the top bits of its mixed
hash. A probe is one load and one compare per row, with no branch on the data,
so its cost does not depend on the filter's contents. A filter built from the
distinct hashes spends 32 to 64 bits on a key, about 0.04% false positives at
most, and at the limit it fits in 64 KiB. Like any hash filter it may pass a
row whose key it was not given, never the other way round, so a join still
decides every match.

Lanes never keep copies of the Bloom filter: a process has one per filter,
sized by the build estimate and not by the number of build lanes. oz-lang has
no atomic operations, so lanes queue their hashes by stripe, a range of words,
and insert them under the stripe's lock. In a distributed query each fragment
sends a copy of its process's Bloom to every fragment that probes the filter.

Each probe task owns its counters and weak-Bloom
pause policy. Worker migration does not move this state between tasks. Aggregate
instrumentation snapshots are read only after execution stops. Before allocating
a mask or computing filter hashes, a task checks whether the filter is ready and active.
An inactive filter passes the batch through. Source-computed hashes share the
source rowset's lifetime through shuffle views; materialized shuffle batches
gather their existing hashes alongside the columns.

Every operation on filter contents runs in the `runtime-filter` kernel
(`qdb/kernel/join/runtime_filter.oz`): key accumulation and deduplication,
Bloom insertion, merging and probing. It compiles with the query
kernels when the first join with a filter is lowered. The query's
`TRuntimeContext` holds it and is passed to the binding factory, so a filter
cannot be created without it.

The kernel has four entry points: `rf_build` adds a batch to a producer's
contribution, `rf_publish` merges the contributions, `rf_probe` tests a batch,
and `rf_insert` inserts a full queue into the shared Bloom words. They work on
state structs that point to storage provided by C++. `rf_build` returns early
when it needs C++, for storage such as the queues on overflow or for the
insertion of a full queue, and continues from the same row.
`TRuntimeFilter` keeps the buffers, producer completion, publication, counters
and the pause policy.

`AttachRuntimeFilters` estimates how many probe rows the filter can reject from
the [distinct counts](optimizations.md#rows-of-an-operator) of the build and probe keys,
each at most the rows of its input. It compares saved shuffle and join work with the
cost of building and probing the filter, including a penalty when attaching the
filter forces a build-first join below the usual 10:1 asymmetry threshold.
An approximate count, one cut to the rows, and the product of a composite key's
counts get a safety margin; a missing count or a nonpositive estimated benefit
leaves the join unfiltered. A build input that itself tests a runtime filter on the join keys
counts with the key values that filter is estimated to keep, so a filter can
pass along a chain of joins. In `d JOIN (SELECT g.k, sum(x.s) FROM g JOIN (SELECT
k, sum(v) AS s FROM t GROUP BY k) x ON g.k = x.k GROUP BY g.k) y ON d.k = y.k`
with a selective `d`, `g` tests the filter of `d` and publishes its own to the
scan of `t`. These work weights are heuristics and need
calibration against representative queries before relying on them for precise
latency predictions.

The same costs choose where the filter is tested: at the input of its join, or
deeper, through the operators that keep its keys, down to the scan. A deeper test
reads more rows, but the rows it rejects skip the work in between. The largest
part of that work is another join: its shuffle and probe, and the decoding of the
columns it carries. In `(sales ANTI JOIN returns) JOIN dates`, the filter built
from `dates` is therefore tested in the `sales` scan. The rows that the crossed
join would drop with a filter of its own do not count, because they skip its work
anyway: when the crossed join keeps one month of sales, the filter of the join
above it is tested on that month and not on the whole table.
