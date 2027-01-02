# Automatic scan parallelism

The default execution mode is threaded, with one worker per logical CPU reported
by `std::thread::hardware_concurrency()` (at least one if unknown). CLI execution
and native plan-export requests share these defaults. No scheduler settings are
needed; `[scheduler] mode` and `workers` remain explicit overrides. Lowering and scan splitting use
`[scheduler] plan_width` (default: `workers`; in `qdbd` the nodes times `workers`), the threads use `workers`.

Leaving `[scan] max_tasks` at 0 enables per-source sizing in the threaded scheduler.
An explicit positive value is a cap for every source, including `1` to keep
scans serial. The single scheduler defaults to one scan task. Sources without
row-group metadata keep their original single source task.

For each source, the lowerer first prunes columns and row groups. Let `R` be the
remaining row count, `B` the uncompressed bytes of selected Parquet columns,
`G` the remaining row-group count and `W` the worker count. The automatic cap is:

```
size_tasks = max(1, ceil(R / 1,048,576), ceil(B / 67,108,864))
budget = W if the source feeds a join, otherwise 2 * W
max_tasks = min(size_tasks, G, budget)
```

The row grain is the setting `ScanSplit.TargetRowsPerTask`; zero disables it.
Missing size estimates leave the source serial. An empty pruned scan produces
an empty source task. Join detection follows shared CTE materializations as
well as ordinary operator inputs.

The worker cap for join inputs limits fan-in and queue overhead. Large scans
without joins can use additional lanes to overlap scan and downstream work.
These are initial heuristics, not a claim of optimality for every query.
`--verbose` prints each automatic cap, actual task count, remaining rows,
row groups and projected bytes.

Splits are contiguous row-group ranges. For a cap `M`, each range contains at
most `ceil(G / M)` groups, so the actual lane count can be less than `M`. For
example, 59 groups capped at 18 produce 15 lanes.

## Morsels

Equal ranges of row groups are not equal work: row groups differ in size, and a
lane falls behind when its consumer is slow or its worker runs other tasks. The
lanes of a split scan therefore share their work, as in morsel-driven
parallelism ([Leis et al., SIGMOD 2014](https://doi.org/10.1145/2588555.2610507)).
Lowering cuts each split into morsels: runs of the split's row groups with at
least `[scan] morsel_rows` rows, 262,144 by default (one batch of the Parquet
reader); the last morsel of each split may be shorter. A morsel holds whole row
groups because a reader cannot start inside one without decoding the rows
before it.

The lanes of one scan in one graph put their morsels into a shared queue while
the graph is built. A lane takes the next morsel whenever it has read the last
one, so a lane that is slow or starts late leaves the rest to the others, and
the lanes finish within about one morsel of each other. Pruning, the lane count
and the operators above each lane do not change; only which lane reads a row
group is decided at run time. `morsel_rows = 0` keeps every range on its lane.

A lane gives its last batch together with its end. A run that only finds the end
would first wait its turn in the ready queue, and with it the runtime filter or
the join side that waits for the end. For that the lane looks whether the queue
is empty, and takes no morsel: it could then wait with work that the other
lanes are free to do. If they empty the queue after the look, the next run
finds the end.

On several nodes each fragment's queue holds the morsels of its own lanes, so
the work is balanced within a node, and the share of a node is still the
static ranges of its lanes.

## Scan lanes and exchange partitions

A hash exchange takes `M` input lanes and produces `N` partitions. Each key maps
to one output partition independently of its source lane, so the exchange
creates `M * N` queues, and the two shuffles of a join `(M_left + M_right) * N`.
Increasing scan lanes therefore increases graph and queue costs even when `N`
stays constant.

By default the planner chooses `N` from the plan. `[shuffle] partitions`
overrides it for every exchange and `[shuffle] max_partitions` bounds it.
