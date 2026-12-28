# Spec 034: what a field was made with - duckdb-ext-common spec 026 (ACLA 6)

- **Status**: implemented (`ACL_BASE` moves to duckdb-acl's spec 262 merge)
- **Date**: 2026-12-29
- **Author**: hugr lab (duckdb-acl spec 262, duckdb-ext-common spec 026)

## Summary

An edge of duckdb-acl's lineage now names the functions a value went through (`AuditLineageEdge::functions`).
acl_otel sends them as the `description` of OpenLineage's transformation: `sum, round`, `emeans_agg (emeans)`.

## Design

- `transformations[].description` ("a string representation of the transformation applied"): the functions in the order
  the node gives them, the innermost first; an extension's with its name in brackets. No functions: no `description`.
- It is a list of names, not an expression: no argument or constant is in the event. The node names none on a mask or a
  filter.

## Compatibility

ACLA 5 -> 6: a node of the other contract version is refused, as before. Re-pinned with duckdb-acl and tresor the same
day; hugr-node takes all three.

## Tests

`test_acl_otel_lineage.cpp`: an edge with two functions, one of an extension; an edge with none has no `description`.
