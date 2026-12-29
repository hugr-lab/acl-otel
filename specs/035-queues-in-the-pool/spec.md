# Spec 035: the queues are counted in memory_limit and bounded in bytes

- **Status**: implemented
- **Date**: 2026-12-29
- **Author**: the owner's rule: what an extension holds is counted in DuckDB's pool. duckdb-acl's own audit queue has
  been since its spec 190; ours were not.

## Problem

- **A queue was bounded by its count of events only**: 10000 records, 10000 spans, 10000 lineage events, and tresor's
  two queues the same. An event has no fixed size: a record of a profiled statement carries its plan, and a lineage
  event of a wide table carries every column and every edge. While a backend is slow or gone, a queue of such events
  can hold hundreds of megabytes.
- **DuckDB did not know.** The bytes were in neither `memory_limit` nor `duckdb_memory()`. A node sized by its
  `memory_limit` could be killed for memory that no number of its own showed.

## Design

- **An event has a weight** (`EventBytes`, `acl_otel_bytes.hpp`): the sizes of what it carries, never the capacities,
  as acl counts its own queue (`AuditEventBytes`). It is an estimate of the heap, not a measurement.
- **A lane has a limit in bytes beside its limit in events** (`EventQueueOf::Bound`). An event that would pass either is
  dropped and counted as `queue`, as before. An event heavier than the whole limit is therefore always dropped.
- **Half of the bytes wakes the worker**, as a full batch does. Heavy events reach the bytes long before 512 of them
  make a batch; without this they would be dropped while the worker sleeps out its flush interval and the backend idles.
- **Two settings**, GLOBAL, read at `acl_otel_start()` as the other sizes of a queue are:
  - `acl_otel_queue_bytes`, 64 MiB: for each of the records, the spans, and tresor's records and spans;
  - `acl_otel_lineage_queue_bytes`, 64 MiB: for the lineage events.

  64 MiB is the default of acl's `acl_audit_queue_bytes`. `0` leaves the count of events as the only bound.
- **The bytes are counted in DuckDB's pool** under the tag `EXTENSION`. They are given back when the transport is done
  with the batch, not when the batch leaves the queue: a slow transport still holds it. What `Stop` loses is given
  back too.
- **A lane holds the `BufferPool`, not the instance.** tresor's last delivery runs while the instance's object cache is
  torn down, and a caller may keep a lane longer than the state does.
- **Shown**: `held_bytes` in `acl_otel_status()` and the gauge `acl_otel.queue_held` (unit `By`), one number for every
  lane.

## What it does not do

- **It counts, it does not ask.** acl's queue asks the pool for room and drops when there is none. Asking may evict, and
  evicting may write to disk; `OnEvent` does no I/O (spec 001, R10.1). So a full pool drops nothing here: DuckDB evicts
  for these bytes with its next reservation. The limit in bytes is what bounds a lane.
- **A lineage payload is shared with acl's ring** and may be counted by both. It is ours to count: once the ring has let
  it go, our queue is what keeps it.
- **The SDK's own buffers** (the OTLP request being built and sent) are not counted. A batch bounds them.

## Testing

`test/cpp/test_acl_otel_sink.cpp`: events past the bytes are dropped and counted while the count of events has room;
the pool's used memory grows by exactly what is held, stays while a batch is in a slow transport, and returns after a
delivery and after a `Stop` that loses events; half of the bytes is sent before a batch is full; `0`; the weight of a
lineage event with edges, and of tresor's.
`test/sql/acl_otel.test`, `acl_otel_lineage.test`: the settings are global, their defaults, `held_bytes` in the status.
