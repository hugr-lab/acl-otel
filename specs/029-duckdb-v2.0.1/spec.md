# Spec 029: duckdb v2.0.1, with the base

- **Status**: implemented
- **Date**: 2026-11-29
- **Author**: the owner (2026-11-29): the family moves to DuckDB v2.0.1 and from then on builds for the 2.0 line's
  latest release, as community-extensions does.

The base (duckdb-acl spec 185) and this extension load on one instance, so they share one duckdb:

- duckdb d54cbbe (v2.0.0) → 8d78114 (v2.0.1).
- extension-ci-tools fe955ed → c551a04, the head of its `v2.0-cyanoptera` branch (`branch = v2.0-cyanoptera` in
  `.gitmodules`).
- The reusable workflows are `@v2.0-cyanoptera`, with `duckdb_version: v2.0.1` and
  `ci_tools_version: v2.0-cyanoptera`.
- `ACL_BASE` is the base's merged commit on v2.0.1: 7bf85ed (duckdb-acl #328).

Nothing in `src/` changes. duckdb's API drift between the two tags is in the PEG parser (the base's spec 185), and this
extension does not read it. One behaviour reaches the profile events this extension exports: since duckdb 68d8266 a
failed or interrupted statement keeps its tree. The base now labels an aborted one `aborted` either way, and the
spans and metrics pass the label through as they did.

## Testing

CI on the new pin: the build, the SQL suite, test-cpp and, in the Linux job, the Marquez e2e against the base's
artifact. Locally on macOS: the suite (230 assertions), test-cpp.

Results: PR CI green - lint and the Linux job (build, suite, test-cpp, the beside-acl proof and the Marquez e2e against
the base's 7bf85ed artifact, after the base's main CI was green); the base's main distribution green on every platform,
Windows included.
