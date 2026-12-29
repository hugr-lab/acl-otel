# Feature specs

We keep one **lightweight spec per feature** here. This is deliberately *not* full spec-kit — no
plan/tasks/constitution machinery, no generated branches. Just a short, honest document per feature
so design decisions are written down and reviewable.

## Layout

Each feature is a numbered folder holding its `spec.md` (plus any feature-local assets):

```text
specs/
  TEMPLATE.md
  001-architecture/
    spec.md
  002-<slug>/
    spec.md
```

## Process

1. **Write a spec first** (or alongside the work): create `specs/NNN-slug/spec.md` from
   `TEMPLATE.md`, where `NNN` is the next zero-padded number and `slug` is a short kebab-case name.
   Fill in the problem, the design, and how it will be tested.
2. **Implement with tests.** Prefer sqllogictest (`test/sql/`); add C++ tests only where SQL cannot
   express it.
3. **Keep the spec current.** When the design shifts during implementation, update the spec. Set
   `Status: implemented` when it lands; reference the spec in the commit/PR.
4. **Supersede, don't rewrite history.** If a later feature reverses a decision, add a new spec and
   mark the old one `Status: superseded by NNN`.

Deeper research and thinking-out-loud lives in a local, un-committed `design/` folder (gitignored) —
specs are the shareable distillation of that work.

## Index

| Spec | Title | Status |
| --- | --- | --- |
| [001](001-architecture/spec.md) | the architecture - one header, one registry, and the wiring that proves it | implemented |
| [002](002-otlp-logs/spec.md) | OTLP logs - every audit event one OpenTelemetry log record, over HTTP/protobuf or gRPC | implemented |
| [003](003-otlp-metrics/spec.md) | OTLP metrics - the base's counters and gauges, our histograms, the opt-in series bounded | implemented |
| [004](004-per-connection-logging/spec.md) | logging on a connection - the level of a session, and where it came from | answered by the base (spec 069 addendum, 2026-09-14) |
| [005](005-enrichment-sampling/spec.md) | enrichment and sampling - the one claim an operator asked for, and the volume they can afford | implemented |
| [006](006-self-metrics-health/spec.md) | the extension's own numbers, and a gauge an orchestrator can act on | implemented |
| [007](007-central-rules/spec.md) | the level rules a fleet writes once, in a table every node reads | implemented |
| [008](008-otlp-traces/spec.md) | OTLP traces - the decision as a span, hung under the request that caused it | implemented |
| [009](009-execution-profile/spec.md) | the execution profile - the span everybody wanted, the sources as events, the tree as a record, the histograms | implemented |
| [010](010-ext-common/spec.md) | the contract from the shared repository - duckdb-ext-common replaces the duckdb-acl submodule | implemented |
| [011](011-tresor-audit/spec.md) | tresor's audit as OTel - the record, the span under the caller's trace, tresor's counters | implemented |
| [012](012-docs-site/spec.md) | the docs site - website/ (Docusaurus), as duckdb-acl's | implemented |
| [018](018-openlineage/spec.md) | OpenLineage transport - the node's lineage facts to a lineage backend, the key from tresor | implemented |
| [019](019-unpin-ci-tools/spec.md) | extension-ci-tools main again - #432 made clang-cl opt-in | implemented |
| [033](033-actor/spec.md) | the pool that acted for the principal - ext-common v0.20.0 (ACLA 5, TRSA 2), duckdb-acl spec 223 | implemented |
| [034](034-lineage-functions/spec.md) | what a field was made with - ext-common spec 026 (ACLA 6), duckdb-acl spec 262 | implemented |
| [035](035-queues-in-the-pool/spec.md) | the queues are counted in memory_limit and bounded in bytes | implemented |
