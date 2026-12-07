# Spec 030: the release mechanics

- **Status**: implemented
- **Date**: 2026-12-07
- **Author**: hugr-lab (the owner, 2026-12-07: prepare duckdb-acl and acl-otel for the release)

## Summary

acl-otel had no way to publish a build. This adds the base's release job (duckdb-acl spec 197) to the
distribution workflow, the description community-extensions builds from, and the docs' install. The
first release follows the base's: `ACL_BASE` is re-pinned to the base's tag first.

## Design

- **The release job** (`distribution.yml`), as the base's: on a pushed `v*` tag, one file per platform
  (`acl_otel.<version>.<platform>.duckdb_extension` - the name starts with `acl_otel.`, since duckdb reads an
  extension's name from its file name up to the first dot), `SHA256SUMS.txt`, a build-provenance attestation
  per file, a GitHub release (a pre-release on a `-` in the tag). The five platforms are named, not
  counted: a missing one and an unnamed one each fail the job. `workflow_dispatch` with
  `rehearse_release` runs the same collection on any ref under `0.0.0-rehearsal.<run>` and uploads it
  as the artifact `release-rehearsal` instead of attesting and publishing.
- **`packaging/community-extensions/description.yml`**: `acl_otel`, `BSL 1.1` (the string thirteen
  community extensions use), the base's exclusions (wasm, osx_amd64), `ref: TBD` until the tag exists.
  community-extensions calls the same reusable workflow at the same duckdb (`8d78114`, v2.0.1) and vcpkg
  commit as our distribution, so a green distribution on the tagged commit is their build, run first.
- **Docs.** README and the site's index show the install from community; getting started adds the
  GitHub release's files with their checksum and attestation check. README's pin line says v2.0.1 and
  `v2.0-cyanoptera` (it still said v2.0.0 and `main`).

### The steps, in order

1. The base's tag (duckdb-acl spec 197).
2. `ACL_BASE` = the base's tag commit; CI green.
3. A rehearsal by dispatch, then the owner's tag.
4. `description.yml`: `ref` = the tag's commit, `version` = the tag's version; the owner submits it.

## Enforcement & security

No code path changes. A rehearsal publishes nothing; its version string cannot be mistaken for a release.

## Testing

The collect step's script on fake artifact directories (the five platforms pass and are named by the
version; a missing platform fails naming it), and a dispatched rehearsal on this branch.

## Follow-ups

- The licence's parameters (Additional Use Grant, Change Date) are the owner's; README says they may be
  revised before the first release, and that sentence goes once they are final.
