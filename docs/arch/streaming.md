# Streaming

A stream is a table that may never end. QDB reads two kinds: a Kafka topic, in
`qdbd` only, and a synthetic table, a seeded generator that gives the same rows
in every run. A query over a stream sends its rows as they come and runs
until its input ends or its client cancels it. An aggregate over a stream must
group event-time windows: it sends each window once a watermark says that no
more rows of the window can come, as in the Dataflow model
([Akidau et al., "The Dataflow Model", PVLDB 8(12), 2015](https://doi.org/10.14778/2824032.2824076)).

## Stream tables

A stream table is an ini file in the data directory: `<table>.kafka`, which only
a `qdbd` built with Kafka reads ([building](../building.md)), or
`<table>.synthetic`, which the CLI and `qdbd` read. The keys of each are on the
wiki pages [Kafka tables](https://github.com/QumirLabs/qumirdb/wiki/Kafka-tables)
and [Synthetic tables](https://github.com/QumirLabs/qumirdb/wiki/Synthetic-tables).

- A *partition* is one stream of rows: a Kafka partition, or one generated
  partition. Each partition is a scan lane of its own, without morsels, and a
  batch never mixes partitions, so the scan parallelism is the partition count.
  `qdbd` gets the partitions of a topic before it lowers the plan.
- A stream has no statistics, no row lookup and no dictionary-encoded columns,
  so the optimizations that need them leave it alone.
- A Kafka read assigns its partition by hand: there is no consumer group and no
  committed offset. `end = none` takes new messages until the query ends;
  `end = latest` stops at the end offset that the read found when it started.
- A synthetic table has a fixed number of rows per partition at a rate on a
  virtual clock. The same seed gives the same rows on every platform, so a run
  is its own reference.

The *time column* of a stream holds its event time. A synthetic table's first
column, a TIMESTAMP, is its time column. A Kafka table names it with `time`: an
integer, a DATE or a TIMESTAMP column, required with `lateness` or `dedup_key`.
These options of a stream table govern its event time:

| Key | Meaning |
|---|---|
| `lateness` | The disorder bound B, in the units of the time column: microseconds for a TIMESTAMP, days for a DATE. Default 0. |
| `late` | What a late row does: `drop` drops and counts it, `fail` fails the query. Default `drop` when B > 0, else `fail`. |
| `dedup_key`, `dedup_ttl` | A key column and a TTL in the units of the time column, both or neither ([duplicates](#duplicates)). |
| `idle_timeout` | Kafka only: milliseconds after which a quiet partition stops holding the windows ([idle partitions](#idle-partitions)). Default 0, never. |

## HOP windows

`HOP(input, time, slide, size [, offset])` in FROM repeats each row of `input`
once per window that holds its time. Window n covers
`[offset + n*slide, offset + n*slide + size)` for n >= 0, so the grid is fixed
and every batch, lane and node agrees on it. The time column is an integer, a
DATE or a TIMESTAMP; slide, size and offset are literals in its units, INTERVALs
for a TIMESTAMP. The size is at least the slide, the offset is less than the
slide, and a row falls into at most 1000 windows. A row before the offset, a row
with a NULL time and a row that its batch's selection dropped fall into no
window. The table-function form follows
[Begoli et al., "One SQL to Rule Them All", SIGMOD 2019](https://doi.org/10.1145/3299869.3314040).

The HOP relation adds `window_start` and `window_end = window_start + size`,
qualified like its other columns (`HOP(...) AS h` gives `h.window_start`). An
aggregate over HOP groups by the window start first, whether `GROUP BY` names
it or not, so every group belongs to one window; without `GROUP BY` the query
gives a row per window that has rows.

HOP runs over tables too. Its task windows each batch on its own: a batch in
time order is cut into views of its buffers, and any other batch is first
copied in time order with a stable sort. So the windows do not depend on the
order of the rows within a batch.

## What runs over a stream

Each plan operator gets a stream property once, from the leaves up: whether its
rows come from a stream, whether they are plain rows, the rows of HOP windows or
the groups of an aggregate over such rows, and, for windows of a stream, the
stream column whose event time they carry. One plan check, in
`qdb/plan/passes/hop_windows.cpp` after decorrelation, refuses what cannot run,
so every route to a construct (JOIN, comma FROM, CTEs, decorrelation, `IN`,
`EXISTS`) meets the same rule. Only the scalar subquery is refused in the
builder:

| Construct | Over a stream | Over HOP of a stream | Over a windowed aggregate of a stream |
|---|---|---|---|
| Filter, projection | yes | yes | yes |
| HOP | yes | no | no |
| Aggregate, `DISTINCT` | no: it would never finish | yes, when its event time traces | no |
| `COUNT(DISTINCT)`, grouping sets | no | no | no |
| Join with a table | yes | yes | no |
| `ORDER BY`, `LIMIT`, `OFFSET`, window functions, `UNION [ALL]` | no | no | no |
| `IN`, `EXISTS` | the stream on the kept side only | the same | no |
| `INTERSECT`, `EXCEPT` | no: each side is a `DISTINCT` | no | no |
| Scalar subquery over it | no | no | no |

The event time of HOP's windows is HOP's time argument, traced down through
filters, plain renames and CTE references to a column of the stream. When the
table names its time column, HOP must use it. The trace stops at an expression
and at a join (tracing through a join is #1310). The aggregate is then refused
with an error that says where the trace stopped: "an aggregate or DISTINCT over
a stream is not supported: ...". To combine a stream with a table, join
the windows: HOP over the stream, then the join, then the aggregate. Only the
scans of the stream below such an aggregate track event time; any other query
over a stream sends no watermarks and needs no order.

A join meets at most one stream or HOP, and neither may be on the
null-supplying side of an outer join. A stream or windows of HOP on the
filtering side of `IN`, `EXISTS`, a SEMI or ANTI join, `INTERSECT` or `EXCEPT`
are refused, because that side is stored whole. The table is the build side
whatever the estimates, and a runtime filter may go only from the table to the
stream scan; stream tables carry no statistics, so none is chosen today. Join
order is free among the tables. A keyless inner join streams the stream and
broadcasts the table. The other keyless joins store their right input, so a
stream there is refused. Outer joins with a stream, and SEMI or ANTI joins
with a stream and a residual, run on the row join table ([join](join.md)),
because the symmetric table would have to build the stream and would hold its
watermarks until it ends. A hash shuffle of a stream sends its open batches
whenever its input has none, so rows do not wait for full batches.

## Event time and watermarks

The watermark W of a lane bounds the event times of the rows the lane has not
sent yet: every later row has a time at or after W. A watermark is an item of
its own in a lane, in order with the batches. Between nodes it is a message
numbered with the data chunks, so the receiver orders it the same way and the
flow-control window counts it as a chunk of no bytes.

### At the scan

The scan of partition p keeps the largest time it has read, and its watermark
is W_p = max(0, largest time - B). That is a heuristic watermark in the sense
of the Dataflow model: rows may come out of time order by up to B. A row below
the largest time of the earlier batches less B is *late*: `late = drop` removes
it from the batch's selection and counts it, and `late = fail` fails the query
with the partition, the row's time and the bound. A row below the largest time
of its own batch less B is not late. With B = 0 and `fail` each row is checked
against the row before it, so the time of a partition must not decrease. A time
below 0, such as a TIMESTAMP before 1970, keeps W_p at 0: it is before every
window.

### Through the graph

| Operator | Watermark of its output |
|---|---|
| Filter, projection, fused pipeline | The input's, after the rows of the batches before it. |
| HOP | W' = the start of the first window that holds W, or 0 before the offset: every later row falls into windows that start at or after W'. |
| Join | The streamed input's, once the stored input has ended. Until then the join holds it: a stored probe row may still pair with a build row to come. A table carries no watermark. |
| Hash shuffle | The input's, sent to every partition after the rows before it. |
| Gather, a merge of lanes (also the receiving side of a shuffle) | The minimum over the lanes that are neither drained nor idle, sent only when it rises. |
| Windowed aggregate | Its bound, after the windows the bound closes. |

A stage kernel takes a watermark through its flush entry
([dispatch](dispatch.md)): it fills an output and is called again, passes the
bound on, holds it until a later call, or keeps it for itself. With lanes in
FIFO order a row that passes its scan is late nowhere else, unless its
partition was [idle](#idle-partitions): a sender's W is at most the times of its
later rows, and a merge takes the minimum. Beyond the bound at the scans no
operator needs its rows in time order, as in out-of-order processing
([Li et al., "Out-of-Order Processing", PVLDB 1(1), 2008](https://doi.org/10.14778/1453856.1453890)):
rows pass as they come, and the watermark alone tells the windowed aggregate
that a window is complete.

### The windowed aggregate

Over HOP of a stream the final aggregate is the windowed sink. The window start
is its first key, so it keeps one hash table per open window, ordered by start.
A batch of HOP holds the rows of one window, so a row costs one compare with
the start of its run. On a bound W' it emits every window that starts before
W', which are the windows that end at or before W, in start order, frees each
table whole, and passes the bound on. A finite stream emits the windows left at
its end. The tables of a window start small, as a window holds a slice of the
groups. There is no partial phase before the shuffle: its groups would wait for
the end of the input.

The rows of a window that has closed are late at the aggregate. A scan drops
every row below its own W_p, and a window closes only on the minimum over the
partitions, so such a row comes only from a partition that was idle. The
stream's `late` rules it as at the scan: `drop` counts the late *window rows*
(with overlapping windows a row gives one per closed window, and its copies into
open windows stay in the answer), and `fail` fails the query.

A kernel reports numbers to its task through counters in the task's memory,
which the kernel's parameters point at: the late window rows, and a query error
with its details. The kernel writes them during a call and returns an error
status for a query error; the task reads them between calls and throws the
error's text.

## Idle partitions

A merge takes the minimum over its lanes, so a partition without rows holds
every window. With `idle_timeout` T, a Kafka partition that has been read to its
end and has had no message for T is idle: its lane sends an idle mark instead
of W, and the merges leave the lane out of their minimum until its next row, as
sources that declare themselves idle are left out in
[Akidau et al., "Watermarks in Stream Processing Systems", PVLDB 14(12), 2021](https://doi.org/10.14778/3476311.3476389).
A merge never lowers what it has sent: it sends the larger of that and the
minimum over the active lanes. With every lane idle it sends one idle mark at
the W it sent, so W stays: no rows means nothing new to close.

A partition that comes back may be below the merged W, and its rows of closed
windows are late at the windowed aggregate. With B = 0, `late` defaults to
`fail`, so a table with `idle_timeout` usually sets `late = drop`. T must be
well above the broker's fetch wait, or a live partition can look idle between
two fetches. A read that ends (`end = latest`) is never idle, and
`idle_timeout` is refused with it.

## Duplicates

With `dedup_key` and `dedup_ttl`, the scan lane of a partition drops repeats of
a key. A row that is not late is a duplicate when the lane has kept a row of its
key at a time at or above the row's time less the TTL; a kept row later than
the row counts too, as rows within B come out of order. The rule is one of event
time, so where the batches break does not change the answer. The late check
comes first: a late row is no duplicate and keeps no key. A duplicate is dropped
and counted, and still raises W_p. Dedup runs at the scan, before the query's
WHERE, so a row that the filter drops still keeps its key.

The lane keeps the latest kept time of each key. After each batch it forgets
the keys whose time is below W_p less the TTL, which only frees memory: a row
that is not late has a time at or above W_p and cannot match them. The state is
per partition, so a key repeated in another partition is kept, and duplicates
must share a partition (in Kafka, the message key). The key column is an
integer, a DATE or a TIMESTAMP; floats are refused.

## Memory caps

Two settings of `[stream]` bound the state that grows when event time stalls:
`max_window_groups`, the groups in all open windows of one windowed aggregate
task, and `max_dedup_keys`, the dedup keys of one scan lane. Past either the
query fails with an error that names the setting, the count and the bound;
nothing is evicted or spilled. Each is checked once per batch, so a count may
pass its cap by one batch. The windows that a batch touches count until the
watermark after the batch closes them.

## Results and progress

`qdbd` sends the answer of `/api/run` while the query runs, as a chunked HTTP
body. The numbers known only at the end are trailers: `X-Qdb-Rows`,
`X-Qdb-Execute-Seconds`, and the dropped rows, `X-Qdb-Late-Rows` (late rows at
the scans), `X-Qdb-Late-Window-Rows` (late window rows at the windowed
aggregates) and `X-Qdb-Duplicate-Rows`. An error after the first rows ends the
body with its text and without the last chunk, so the client sees an incomplete
answer. The result sink keeps at most a window of unconfirmed chunks
(`[transport] window_chunks`, `window_bytes`), and the client's writes confirm
them: a client that does not read stops the query at that window, a write that
waits longer than `[http] write_timeout_ms` cancels it, and so does a client
that hangs up. The CLI prints each count above 0 on stderr.

With `Accept: text/event-stream` the body is server-sent events instead:

| Event | Data |
|---|---|
| `rows` | A part of the answer, as the plain body has it. |
| `progress` | `{"window_bound", "close_delay_ms", "late_rows", "late_window_rows", "duplicate_rows"}`, when the window bound has risen since the last part. |
| `end` | The totals of the trailers. |
| `error` | An error after the first part. The body then ends without its last chunk, and an answer whose rows hold a carriage return fails this way. |

`window_bound` is W' at the input of the result sink, in the units of the
stream's time column: every window that starts below it has closed, and its
rows are in the `rows` events before. It is not event time but a window start,
at most W. The rows of a window come from every task of the windowed aggregate
in no fixed order, so the bound, not the order of the rows, tells a client that
a window is complete. Only a query with an
aggregate over HOP of a stream has a bound; other queries send no `progress`,
and their counts come in `end`. The counts are totals so far: each compute
actor sends its deltas with its watermarks and its finish, after its data, so
the totals of `end` equal the trailers.

`close_delay_ms` is the wall time from the stream scans reaching the event time
W of the bound to the result sink sending the bound, after the rows of the
windows below it. A watermark carries the steady-clock time when the scans
reached it. HOP keeps that time for W'. A gather dates a rise of its minimum to
M by the latest, over its lanes, of the first mark at or above M. Between nodes
a watermark carries its age by the sender's clock, and the receiver dates it
back by that age, so node clocks are never compared and only the transit time
is left out. No window is recorded, so the progress of an endless stream keeps
no state. A `progress` event goes out with the next part the client fetches;
there is no timer.

## Known limits

- `dedup_key` needs an aggregate over HOP of the table above its scan: the
  watermark of that scan evicts the keys. Any other query over such a table is
  refused.
- A join between the stream scan and HOP stops the event-time trace; join the
  windows instead.
- Joins of two streams and window joins are not supported.
- A windowed aggregate has no partial phase before its shuffle.
- Late rows are dropped and counted or fail the query; there is no side output.
- With every partition idle the last windows stay open until a row comes or
  the stream ends.
- No exactly-once delivery, durable state or replay after a restart.
- HOP runs in the native runtime only; the browser export refuses it.
