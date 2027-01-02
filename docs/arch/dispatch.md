# Dispatch architecture

This document describes how a stage of the plan runs: what its kernel does, and
what is left for the host that drives it. There are two hosts, the C++ scheduler
and the JavaScript runtime in the browser, and both drive the same kernels.

## Stages

| Stage | Runs in | Host code |
|---|---|---|
| filter, project, aggregate (also partial and grouping sets), sort, window, every join | a stage kernel: `qdb/kernel/state/*.oz` with the query's functions in its slots | one driver for all of them: `TKernelTask` in C++, `KernelTask` in JavaScript |
| source, sink | host | reads files, writes results; a scan lane that a pipeline reads one-to-one runs in the pipeline's task |
| limit, merge of sorted streams, window routing, CTE spool, late materialization | host | a small task of its own |
| hash shuffle, runtime filter | host, with a kernel for the work per row | routes batches; waits until a filter is complete |

The list names the stages a reader meets in a plan; `TNodeBody` in
`qdb/scheduler/spec/graph_spec.h` has them all. The browser runs a subset: sources,
stage kernels, limit, UNION ALL and CTEs.

A host knows nothing about predicates, keys, aggregates or join types. It moves
batches and calls the kernel.

## The stage kernel

A stage kernel has three entries ([#298](https://github.com/QumirLabs/qumirdb/issues/298),
`qdb/kernel/abi.h`):

- `create(params) -> state`. The params hold the query's regular expressions, the
  string arena of the task (none in the browser), the words of the stage:
  numbers from the plan such as key columns or a limit, the task's counters
  (none in the browser either), where the kernel reports numbers and a query
  error, and the cache that a table can fill on the machine that runs the kernel. The
  host never looks into the state.
- `execute(state, port, input, output) -> status`. It takes at most one input
  batch and fills at most one output batch. A null input ends its port.
- `flush(state, port, bound, output) -> answer`. It takes a watermark of input
  `port` on a stream ([streaming](streaming.md#through-the-graph)): the kernel
  fills an output and is called again, passes the bound on, holds it until a
  later call, or keeps it for itself.

| Status | Meaning |
|---|---|
| `NEED_INPUT(p)` | call again with the next batch of input `p` |
| `PREFER_INPUT(p)` | the same, but a batch of another open input will do while `p` has none |
| `HAS_OUTPUT` | call again without input, there is more output |
| `FINISHED` | no more output |
| `ERROR` | the query fails |

The state machine of an operator is in the library, which is compiled once, ahead
of time in a native build. What depends on the query is generated for it: the
predicate, the key hash, the update of the aggregates. `create` gets these
functions as function pointers, the slots. A slot is called once per batch or per
output, so the loop over the rows stays inside the generated code.

## The driver

```text
status = HAS_OUTPUT        # so the first call has no input: the kernel names the input it wants
loop until there is an output batch with rows, or status is FINISHED:
    unless status is HAS_OUTPUT: fetch the input it asks for
        no batch yet: return NEED_DATA to the scheduler
    status = execute(state, port, input, output)
push the output batch, if any
```

`PREFER_INPUT` matters for a join that stores both inputs. The tasks of such a join
read from the same shuffles. If each task waited for one side only, two of them
could wait for different sides while the full queues of the other sides block both
shuffles, and the query would hang.

A task wakes every producer that waits for room in a queue the task has emptied, not
only that of the input it asks for. An input that the kernel doesn't read yet fills
its queue, and its producer stops there. It goes on only when the queue is empty, so a
kernel that stops reading an input with batches left in its queue must not wait for
anything that needs the producer of that queue.

## Ownership

| What | Owner |
|---|---|
| input batch | lent to the kernel for one call; a kernel that needs it longer keeps it (`qdb_kernel_keep`) and gives it back as early as it can |
| output batch | the consumer; its owner record frees the buffers and the input batches that the output points into |
| state, hash tables, arenas | the heap of the task; freed with the query, also after an error or a cancel. A kernel frees a large table earlier when nothing reads it any more |
| kept batches that were not given back | the driver releases them when the task ends |

The [scheduler runtime](scheduler_runtime.md) describes tasks, connections and
lanes, [aggregation](aggregation.md) and [join](join.md) the algorithms of the
kernels.
