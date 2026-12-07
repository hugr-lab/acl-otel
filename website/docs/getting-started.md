# Getting started

## Install and load it beside acl

acl-otel is a loadable extension for the same DuckDB as acl, **v2.0.1**. community-extensions signs
and serves both for Linux amd64/arm64, macOS arm64 and Windows (MSVC and MinGW):

```sql
INSTALL acl FROM community;
INSTALL acl_otel FROM community;
LOAD acl;
LOAD acl_otel;
```

Each [GitHub release](https://github.com/hugr-lab/acl-otel/releases) carries the same builds, one file
per platform, with `SHA256SUMS.txt` and a build-provenance attestation per file. These files are
unsigned, so DuckDB loads them only when started with `-unsigned`:

```sh
sha256sum -c SHA256SUMS.txt --ignore-missing
gh attestation verify acl_otel.<version>.linux_amd64.duckdb_extension --repo hugr-lab/acl-otel
duckdb -unsigned -c "INSTALL '/path/to/acl_otel.<version>.linux_amd64.duckdb_extension'"
```

Keep the file name starting with `acl_otel.`: DuckDB takes the extension's name from the file name, up to
the first dot. Give the path whole; macOS refuses a relative one.

On load it attaches to acl's audit registry, in either load order. `acl_otel_stop()` and `acl_otel_start()` detach and
re-attach it; DuckDB never unloads an extension.

## Point it at a collector

```sql
SET GLOBAL acl_otel_endpoint = 'http://otel-collector:4318';   -- /v1/logs, /v1/metrics, /v1/traces are appended
-- or gRPC: SET GLOBAL acl_otel_endpoint = 'otel-collector:4317'; SET GLOBAL acl_otel_protocol = 'grpc';
```

Every setting at its default means that the standard OpenTelemetry environment decides
(`OTEL_EXPORTER_OTLP_ENDPOINT`, `_PROTOCOL`, `_HEADERS`, …). A container that is already configured
the OpenTelemetry way needs no `SET`. **Headers come from the environment only**, so no setting ever
carries a bearer token.

## See it work

```sql
SET GLOBAL acl_audit_level = 'all';        -- acl's own level (off / denied / decisions / all)
-- ... statements under a principal ...
SELECT acl_audit_flush();                  -- acl hands its queue to the sinks
SELECT acl_otel_flush();                   -- we export what is queued, and wait
SELECT acl_otel_status();                  -- what arrived, what was dropped and why
```

The status is one JSON document. It shows whether the extension is attached, the transports, the
queue, every counter, the metrics, health, where the rules came from, the span lane, and tresor.

To look at the records, metrics and spans instead of reasoning about them, the repository has a local
stack: a Collector, Loki, Prometheus, Tempo and Grafana. See [Deployment](deployment.md#a-local-stack).

## Next

- Audit some roles more than others: [Levels and rules](levels-and-rules.md).
- Turn on spans: `SET GLOBAL acl_otel_traces = 'linked'` ([Traces](traces.md)).
