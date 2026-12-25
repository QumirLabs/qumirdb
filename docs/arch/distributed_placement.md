# Distributed placement

Node selection and compute actor creation have separate owners. The Scheduler
keeps node heartbeats and a round-robin cursor. It returns distinct local
scheduler IDs to the Query and retains no state for that request. Selection is
advisory: a selected node may fail before actor creation.

After receiving the placement, the Query creates a Collector. The Collector
splits the requested actor count evenly across the selected local schedulers
and requests creation directly. Local schedulers allow oversubscription; the
advertised worker count is not an admission limit.

The Collector gathers replies until all selected local schedulers respond, an
error occurs, or the allocation times out. It sends one result to the Query and
terminates. On failure it stops the compute actors whose IDs it has received;
it does not wait for late replies. Duplicate replies do not count toward
completion.

A compute actor runs its graph until the Query stops it. A Query on another node
may be lost with its node, or its stop may be lost on the way, so the compute
actor's periodic status is also a heartbeat: the Query answers each status of its
own compute actors on other nodes, and a compute actor that gets no answer to 10
statuses in a row stops its graph and frees its slot as if the Query had stopped
it. Loss is a timeout rather than a connection event, since a node that dies with
its host or is cut off closes no connection. A compute actor on the Query's own
node shares its process and needs no heartbeat.
