---
description: OpenTelemetry logs, metrics and traces for the audit events of acl.
license: BUSL-1.1
---

## See who read what, in the monitoring you already have

[acl](https://hugr-lab.com/extensions/acl/) decides what each role may see. acl_otel sends these decisions to
any OpenTelemetry collector, and from there to Grafana, Application Insights or whatever you use.

### Point it at your collector

```sql
SET GLOBAL acl_otel_endpoint =
  'http://otel-collector:4318';
SET GLOBAL acl_audit_level = 'all';
```

### Check that it arrives

```sql
SELECT acl_audit_flush();
SELECT acl_otel_flush();
SELECT acl_otel_status();
```

## What you get

- **Logs.** A record for each decision and session: who, which objects, allowed or denied, and why.
- **Metrics.** The counters of acl, and histograms of how long its work takes.
- **Traces.** Turn them on, and a decision appears as a span under the request that caused it, if the client sends
  its trace context.

## Record more where it matters

Choose the level by role, user or the way they connect. The first rule that fits a session decides. Statements that a
gateway sends with `ACL ROLE` follow `acl_audit_level`.

```sql
SET GLOBAL acl_otel_level_rules = '[
  {"role": "analyst", "door": "flight", "level": "all"},
  {"level": "denied"}]';
SET GLOBAL acl_otel_traces = 'linked';
```

## Good to know

- There is no release yet: what you install is the latest build of `main`, and it may change.
- A decision never waits for the collector: acl reports an event after it has decided. If the collector is away, events
  can be lost, and `acl_otel_status()` counts them.
- Tokens for the collector come only from the standard variable `OTEL_EXPORTER_OTLP_HEADERS`, never from a
  setting.
- You may use it in production. Offering it to others as a hosted or managed service needs a commercial license.
  Each version becomes Apache 2.0 four years after its release.

More in [the documentation](https://hugr-lab.github.io/acl-otel/).
