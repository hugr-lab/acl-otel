# Spec 028: re-pin duckdb-ext-common to v0.17.0

- **Status**: implemented
- **Date**: 2026-11-28

duckdb-ext-common moves from v0.12.0 to v0.17.0, the tag duckdb-acl's spec 184 and tresor's spec 048 build against.
duckdb stays at the v2.0.0 tag.

- hugr-node builds acl, tresor and acl_otel into one extension and checks that the three copies of `contracts/*.hpp`
  and `hooks/*.hpp` are the same files. tresor's spec 048 changes `tresor_audit.hpp`, so acl_otel moves with them.
- `tresor_audit.hpp` (`TRSA 1`, unchanged) documents a new kind, `mint` (a computed parameter), and the reason codes
  `invalid_input` and `rate_limited`, in comments only. acl_otel passes a tresor event's kind and reason code through
  as attributes, so nothing changes in the records or spans.
- The new neutral contract, `contracts/secret_compute.hpp` (`SCMP 1`), is neither read nor provided here.
- v0.13.0 to v0.16.0 changed only the OIDC core, which acl_otel does not compile.
- Nothing in `src/` changes.
- **The Marquez e2e follows duckdb-acl's spec 158** (found by this PR's CI; main had not run since 2026-11-05): the
  e2e loads the base's latest distribution artifact, where an object's column list is a SELECT list and a grant's
  `COLUMNS` tests names. `ssn = NULL` became `NULL::VARCHAR AS ssn`, the grant's `address.city` (spec 102's path,
  gone) became `address`, and the tag check wants `address` visible.

## Addendum (2026-11-29): the tag moved

ext-common moved the v0.17.0 tag from 37d542e to 046e1ed (its #26, before any release used it). That commit amends
`contracts/secret_compute.hpp`, which acl_otel does not read, and `SCMP` stays version 1. hugr-node's check hashes
`contracts/*`, so acl_otel re-pins to 046e1ed with duckdb-acl (spec 184's addendum) and tresor 0.2.0. Nothing in `src/`
changes.

## Testing

CI on the new pin: the build, the SQL suite, test-cpp and, in the Linux job, the Marquez e2e.
