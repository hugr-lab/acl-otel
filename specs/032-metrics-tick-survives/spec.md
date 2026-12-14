# Spec 032: a metrics tick survives a reader that throws

- **Status**: implemented
- **Date**: 2026-12-14
- **Author**: found by hugr-platform's load test (its spec 028). An etl node stopped cleanly, then the process ended with
  `terminate called after throwing an instance of 'duckdb::BinderException'` / `acl catalog: database instance is gone`.
  duckdb-acl spec 221 fixes acl's side; this is the defence in depth the owner agreed to (2026-12-14).

## Problem

- **The tick reads other extensions' state.** The metrics thread builds a tick from the base's counters and gauges
  (`AuditGauges::Snapshot`), and from our own numbers (`SetSelfMetrics`). A gauge is a reader that another extension
  registered: acl's `acl.sessions.max` reads a setting through its policy store.
- **That state can go away before the thread does.** A DuckDB instance's destructor detaches every database first and
  resets its object cache after that. Our state, and with it the metrics thread, lives in the object cache. A tick
  that falls in between reads gauges whose owner is half gone. acl's threw "database instance is gone".
- **Nothing caught it.** `Run()` and `AuditGauges::Snapshot` let it escape the thread, so the process called
  `std::terminate`: an abort after a clean stop, on a node being scaled down.

## Design

- `Build` reads the gauges and our own numbers each in a `catch (...)`. A reader that throws leaves its series out of
  that tick. The counters, the histograms and the other readers' series still go.
- `Run` wraps the whole tick in a `catch (...)`. Only `Stop` ends the thread.
- Each failure counts `read_errors` (`MetricsStats`). The metrics status shows it (`acl_otel_status()`'s metrics
  part, `"read_errors"`). A reader's text is another extension's, so it is not logged.
- No change to what a successful tick sends.

## Not here

- acl's gauges no longer throw once the instance is gone (duckdb-acl spec 221).
- `AuditGauges::Snapshot` catching per reader would belong to duckdb-ext-common's contract. It would need a tag and a
  re-pin of acl, tresor, acl-otel and hugr-node, so it is left for the next contract change.

## Tests

- `test/cpp/test_acl_otel_metrics.cpp`: a gauge reader that throws "database instance is gone" and an own-numbers
  reader that throws. The tick still exports the counters without the gauge's series, `read_errors` is 2 (in the
  status too), and the started thread keeps ticking.
- Without the catches the test aborts (`Abort trap: 6`), as the node's process did.
