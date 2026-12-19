# Spec 033: the pool that acted for the principal - duckdb-ext-common v0.20.0 (ACLA 5, TRSA 2)

- **Status**: implemented (the re-pin to the tag v0.20.0 and `ACL_BASE` at duckdb-acl's spec 223 merge follow the
  owner's word on both)
- **Date**: 2026-12-19
- **Author**: hugr lab (duckdb-acl spec 223, duckdb-ext-common spec 023, tresor spec 061)

## Summary

duckdb-acl spec 223 lets a service's pool run a statement as its user; `Principal::actor` (duckdb-ext-common spec 023,
ACLA 5) names the pool on every event of such a statement, and tresor's events name it too (`actor`,
`actor_session`, TRSA 2). acl_otel re-pins to that contract and exports the pool beside the principal.

## Design

- Logs (audit records): `acl.actor.subject`, `acl.actor.issuer`, `acl.actor.client`, `acl.actor.session` - present only
  when a pool acted (the principal acting for itself: none). The actor's roles are not exported: who acted is named,
  what it may do is acl's.
- tresor records: `tresor.actor` (`subject:<issuer>|<sub>`), `tresor.actor_session`.
- The lineage identity facet stays the principal's.

## Compatibility

ACLA 4 -> 5, TRSA 1 -> 2: a build of this repository refuses a node of the other contract versions (`Reach`), as
before. Re-pinned with duckdb-acl and tresor the same day; hugr-node takes all three.

## Tests

`test_acl_otel_otlp.cpp`: the allowed statement's record carries the four attributes, the denied one (no actor) none.
`test_acl_otel_tresor_otlp.cpp`: a lookup's record carries `tresor.actor` / `tresor.actor_session`.
