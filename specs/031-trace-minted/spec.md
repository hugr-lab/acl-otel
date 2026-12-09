# Spec 031: ext-common v0.18.0 - a trace the node made is not the caller's

- **Status**: implemented
- **Date**: 2026-12-09
- **Author**: the owner (2026-12-09, duckdb-acl spec 204, option A): acl makes a trace for a statement whose caller sent
  none, so one `trace_id` follows a statement from acl's event to tresor-server's audit.

duckdb-ext-common moves from v0.17.0 (046e1ed) to v0.18.0 (a64f13c, its spec 021). duckdb stays at v2.0.1.

`ACL_BASE`, the base the beside-acl proof loads, moves from 7bf85ed to 8f9ba53: duckdb-acl #368 (70832cd) plus a docs
commit (#369). The main run at 70832cd was superseded, so the artifact comes from the run at 8f9ba53.

- **ACLA 4**: `AuditEvent::trace_minted`, after `traceparent`. acl sets it when it made the `traceparent` itself:
  random ids, flags `00`. `AuditHooks::CONTRACT_VERSION` 3 → 4, so a build on v0.17.0 no longer attaches to an acl on
  v0.18.0, and the reverse. The re-pin is the same day as acl's (its #368), tresor's (its spec 054) and hugr-node's,
  whose check hashes `contracts/*`.
- **ACLC 3** (`acl_connection.hpp`: `AclStatementTrace`, `PublishTrace` / `CurrentTrace`) is tresor's to read. acl_otel
  reads no connection.

## What a minted trace is here

Before ACLA 4 the statement had no `traceparent`. A minted one is not the caller's decision. Its `00` flag says
nobody sampled it, not that a caller chose not to record. So acl_otel reads it as the untraced statement it was, with
one difference: the trace id is now the node's own.

- **Spans** (`SpanCandidate`, `IdentityOf`):
  - `linked` builds none, as for an untraced statement, and does not count it as `unsampled`.
  - `all` roots the decision's span in the minted trace id, with no parent: no span has the minted parent id. The
    span is sampled, as an orphan's is.
  - The execution hangs under its decision in the same trace (both events carry the note's trace) and is linked to
    it. Before, both used the trace id derived from the node and the decision's seq. Now the span shares its id
    with acl's events and with the secrets service's audit.
- **Records**: a minted trace gives the record its trace id and flags but no span id, since no span has it.
  `acl.trace_minted = true` marks the record. A caller's trace is unchanged: trace and span id, no mark.
- **tresor's lane**: `tresor_audit.hpp` (`TRSA 1`) carries no mark. A tresor event under a minted trace stays what an
  unsampled one is: a record with the trace context, never a span, counted as `unsampled`. A mark there would be
  tresor's contract change.

## Testing

`test_acl_otel_traces_otlp.cpp` covers `SpanCandidate` and `IdentityOf` for a minted decision and its execution:
- `linked`: no span, no `unsampled` count;
- `all`: a root span in the minted trace;
- the execution: under its decision, in that trace, linked to it.

`test_acl_otel_otlp.cpp` covers the record: trace id, no span id, `acl.trace_minted`; a caller's trace has no mark.
CI runs on the new pin: the build, the SQL suite, test-cpp and the Marquez e2e.
