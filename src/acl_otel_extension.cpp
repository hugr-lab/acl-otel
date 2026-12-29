// acl_otel: OpenTelemetry for duckdb-acl's audit (spec 001) - the entry point.
//
// Loaded beside `acl` on the same instance, in either order (C2): Load creates the per-instance
// state, registers the settings and the operator's functions, and attaches the sink and the level
// policy to the base's hook registry (R8.1). Everything registered in SQL is `acl_otel_*`, which the
// base's function gate denies to a principal by prefix (C8) - the surface is the operator's by
// construction. Nothing here enforces, changes a decision, or can slow one.

#ifndef ACL_OTEL_EMBEDDED // spec 024: an extension that builds acl_otel in is the one main
#define DUCKDB_EXTENSION_MAIN
#endif

#include "acl_otel_extension.hpp"

#include "acl_otel.hpp"
#include "acl_otel_lineage.hpp"
#include "acl_otel_metrics.hpp"
#include "acl_otel_otlp.hpp"
#include "acl_otel_version.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

namespace {

using acl_otel::OtelState;

//! a setting the judgement reads through the instance: a session-scoped value would show in
//! current_setting() and change nothing, so it is refused outright (the base's own rule)
void RequireGlobal(const char *name, SetScope scope) {
	if (scope != SetScope::GLOBAL) {
		throw InvalidInputException("%s is global - use SET GLOBAL", name);
	}
}

void AclOtelVersionFunc(DataChunk &args, ExpressionState &, Vector &result) {
#ifdef ACL_OTEL_VERSION_TEXT
	result.Reference(Value(ACL_OTEL_VERSION_TEXT), count_t(args.size()));
#else
	result.Reference(Value(""), count_t(args.size()));
#endif
}

DatabaseInstance &InstanceOf(ExpressionState &state) {
	return *state.GetContext().db;
}

void AclOtelStatusFunc(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &db = InstanceOf(state);
	result.Reference(Value(OtelState::Of(db)->StatusJson(db)), count_t(args.size()));
}

void AclOtelStartFunc(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &db = InstanceOf(state);
	result.Reference(Value::BOOLEAN(OtelState::Of(db)->Start(db)), count_t(args.size()));
}

void AclOtelFlushFunc(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &db = InstanceOf(state);
	result.Reference(Value::BOOLEAN(OtelState::Of(db)->Flush()), count_t(args.size()));
}

void AclOtelMetricsFlushFunc(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &db = InstanceOf(state);
	result.Reference(Value::BOOLEAN(OtelState::Of(db)->FlushMetrics()), count_t(args.size()));
}

void AclOtelTracesFlushFunc(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &db = InstanceOf(state);
	result.Reference(Value::BOOLEAN(OtelState::Of(db)->FlushTraces()), count_t(args.size()));
}

//! spec 018: the queued lineage events, sent now (bounded)
void AclOtelLineageFlushFunc(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &db = InstanceOf(state);
	result.Reference(Value::BOOLEAN(OtelState::Of(db)->FlushLineage()), count_t(args.size()));
}

//! spec 007: create our own schema and table in the database the operator named. The one statement
//! this extension ever writes with, and only when a person runs it.
void AclOtelCreateRulesTableFunc(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &db = InstanceOf(state);
	auto table = acl_otel::SettingString(db, "acl_otel_rules_table", "");
	StringUtil::Trim(table);
	if (table.empty()) {
		throw InvalidInputException("acl_otel_create_rules_table: set acl_otel_rules_table first - the fully "
		                            "qualified name of the table to create, e.g. 'store.acl_otel.level_rules'");
	}
	auto parts = StringUtil::Split(table, '.');
	if (parts.size() != 3) {
		throw InvalidInputException("acl_otel_create_rules_table: acl_otel_rules_table must name a database, a "
		                            "schema and a table, e.g. 'store.acl_otel.level_rules', not '%s'",
		                            table);
	}
	Connection con(db);
	auto schema = con.Query("CREATE SCHEMA IF NOT EXISTS " + parts[0] + "." + parts[1]);
	if (schema->HasError()) {
		throw InvalidInputException("acl_otel_create_rules_table: %s", schema->GetError());
	}
	auto created = con.Query("CREATE TABLE IF NOT EXISTS " + table +
	                         "(seq BIGINT, role VARCHAR, subject VARCHAR, issuer VARCHAR, door VARCHAR, "
	                         "level VARCHAR)");
	if (created->HasError()) {
		throw InvalidInputException("acl_otel_create_rules_table: %s", created->GetError());
	}
	result.Reference(Value::BOOLEAN(true), count_t(args.size()));
}

void AclOtelRulesRefreshFunc(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &db = InstanceOf(state);
	result.Reference(Value::BIGINT(NumericCast<int64_t>(OtelState::Of(db)->RefreshRules(db))), count_t(args.size()));
}

void AclOtelHealthyFunc(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &db = InstanceOf(state);
	result.Reference(Value::BOOLEAN(OtelState::Of(db)->Healthy(db)), count_t(args.size()));
}

void AclOtelStopFunc(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &db = InstanceOf(state);
	result.Reference(Value::BOOLEAN(OtelState::Of(db)->Stop()), count_t(args.size()));
}

//! the transport settings (spec 002): a SET's callback is a plain function pointer, so each setting
//! is one instance of the template below, named by its index into this table
enum class TransportSetting : uint8_t {
	ENDPOINT,
	PROTOCOL,
	TIMEOUT,
	INSECURE,
	CERTIFICATE,
	RESOURCE_ATTRIBUTES,
	SERVICE_NAME,
	CLAIM_ATTRIBUTES,
	PROFILE_PLAN,
	PROFILE_SPANS
};
const char *const TRANSPORT_SETTING_NAMES[] = {"acl_otel_endpoint",     "acl_otel_protocol",
                                               "acl_otel_timeout",      "acl_otel_insecure",
                                               "acl_otel_certificate",  "acl_otel_resource_attributes",
                                               "acl_otel_service_name", "acl_otel_claim_attributes",
                                               "acl_otel_profile_plan", "acl_otel_profile_spans"};

template <TransportSetting SETTING>
void TransportSet(ClientContext &context, SetScope scope, Value &parameter) {
	const char *setting = TRANSPORT_SETTING_NAMES[static_cast<uint8_t>(SETTING)];
	RequireGlobal(setting, scope);
	if (SETTING == TransportSetting::PROTOCOL && !acl_otel::OtlpConfig::ValidProtocol(parameter.ToString())) {
		throw InvalidInputException("acl_otel_protocol accepts 'http/protobuf' or 'grpc', not '%s'",
		                            parameter.ToString());
	}
	if (SETTING == TransportSetting::CLAIM_ATTRIBUTES) {
		acl_otel::ParseClaimAttributes(parameter.IsNull() ? string() : parameter.ToString()); // refused here
	}
	OtelState::Of(*context.db)->Reconfigure(*context.db, setting, parameter);
}

//! the opt-in series' settings (R2.3): like the transport's, one template instance per setting,
//! because a SET's callback is a plain function pointer
enum class SeriesSetting : uint8_t { SERIES, CLAIM, MAX, ALLOWLIST };
const char *const SERIES_SETTING_NAMES[] = {"acl_otel_series", "acl_otel_claim_dimension", "acl_otel_max_series",
                                            "acl_otel_series_allowlist"};

template <SeriesSetting SETTING>
void SeriesSet(ClientContext &context, SetScope scope, Value &parameter) {
	const char *setting = SERIES_SETTING_NAMES[static_cast<uint8_t>(SETTING)];
	RequireGlobal(setting, scope);
	if (SETTING == SeriesSetting::ALLOWLIST) {
		acl_otel::ParseSeriesAllowlist(parameter.IsNull() ? string() : parameter.ToString()); // refused at the SET
	}
	OtelState::Of(*context.db)->ReconfigureSeries(*context.db, setting, parameter);
}

//! spec 018's settings: one template instance per setting, as the transport's
enum class LineageSetting : uint8_t {
	URL,
	ENDPOINT,
	TIMEOUT,
	PHYSICAL,
	SECRET,
	SECRET_TTL,
	BOOTSTRAP,
	QUEUE_SIZE,
	BATCH_SIZE,
	QUEUE_BYTES
};
//! spec 035: what one queue may hold, as acl's own audit queue
constexpr uint64_t QUEUE_BYTES_DEFAULT = uint64_t(64) * 1024 * 1024;

const char *const LINEAGE_SETTING_NAMES[] = {"acl_otel_lineage",
                                             "acl_otel_lineage_endpoint",
                                             "acl_otel_lineage_timeout",
                                             "acl_otel_lineage_physical",
                                             "acl_otel_lineage_secret",
                                             "acl_otel_lineage_secret_ttl",
                                             "acl_otel_lineage_bootstrap",
                                             "acl_otel_lineage_queue_size",
                                             "acl_otel_lineage_batch_size",
                                             "acl_otel_lineage_queue_bytes"};

template <LineageSetting SETTING>
void LineageSet(ClientContext &context, SetScope scope, Value &parameter) {
	const char *setting = LINEAGE_SETTING_NAMES[static_cast<uint8_t>(SETTING)];
	RequireGlobal(setting, scope);
	if (SETTING == LineageSetting::QUEUE_SIZE || SETTING == LineageSetting::BATCH_SIZE ||
	    SETTING == LineageSetting::QUEUE_BYTES) {
		return; // the lane's shape: taken at the next acl_otel_start, as the records' lane's
	}
	OtelState::Of(*context.db)->ReconfigureLineage(*context.db, setting, parameter);
}

void LoadInternal(ExtensionLoader &loader) {
	auto &db = loader.GetDatabaseInstance();
	auto &config = DBConfig::GetConfig(db);

	// R9.1: every setting GLOBAL, acl_otel_*, and never a principal's (the base's SET gate)
	// spec 002: the transport. A SET's callback runs before the value is stored, so the new value
	// is handed to the rebuild explicitly; a config the SDK refuses fails the SET
	config.AddExtensionOption("acl_otel_endpoint",
	                          "acl_otel: the OTLP endpoint - http(s)://host:4318 for http/protobuf (/v1/logs is "
	                          "appended), host:4317 for grpc; '' = the OTEL_EXPORTER_OTLP_ENDPOINT environment, and "
	                          "with neither nothing is exported and every drop is counted (spec 002)",
	                          LogicalType::VARCHAR, Value(""), TransportSet<TransportSetting::ENDPOINT>,
	                          SetScope::GLOBAL);
	config.AddExtensionOption(
	    "acl_otel_protocol", "acl_otel: http/protobuf or grpc; '' = OTEL_EXPORTER_OTLP_PROTOCOL, else http/protobuf",
	    LogicalType::VARCHAR, Value(""), TransportSet<TransportSetting::PROTOCOL>, SetScope::GLOBAL);
	config.AddExtensionOption("acl_otel_timeout",
	                          "acl_otel: seconds an export may take before it fails; 0 = OTEL_EXPORTER_OTLP_TIMEOUT, "
	                          "else the SDK's 10",
	                          LogicalType::BIGINT, Value::BIGINT(0), TransportSet<TransportSetting::TIMEOUT>,
	                          SetScope::GLOBAL);
	config.AddExtensionOption("acl_otel_insecure",
	                          "acl_otel: grpc without TLS; false = the SDK decides (the endpoint's scheme, "
	                          "OTEL_EXPORTER_OTLP_INSECURE)",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(false), TransportSet<TransportSetting::INSECURE>,
	                          SetScope::GLOBAL);
	config.AddExtensionOption("acl_otel_certificate",
	                          "acl_otel: a CA certificate file for TLS; '' = OTEL_EXPORTER_OTLP_CERTIFICATE, else "
	                          "the system's",
	                          LogicalType::VARCHAR, Value(""), TransportSet<TransportSetting::CERTIFICATE>,
	                          SetScope::GLOBAL);
	// spec 005 (R5.1): the only way a claim value reaches a log record. Parsed at the SET so more
	// than sixteen names is refused there, and read by the mapping on every export.
	config.AddExtensionOption("acl_otel_claim_attributes",
	                          "acl_otel: the claim names whose values may be exported, comma separated, as "
	                          "acl.claim.<name>; '' exports none (R5.1)",
	                          LogicalType::VARCHAR, Value(""), TransportSet<TransportSetting::CLAIM_ATTRIBUTES>,
	                          SetScope::GLOBAL);
	// spec 005 (R6.1): the volume an operator can afford. A refusal is never sampled.
	config.AddExtensionOption(
	    "acl_otel_sample_allowed",
	    "acl_otel: the ratio of ALLOWED statements exported - '1' keeps everything, '0.1' a tenth, or "
	    "a JSON object per role like {\"analyst\": 0.05, \"*\": 0.5}; refusals, sessions, doors, policy "
	    "and keys events are never sampled (R6.1)",
	    LogicalType::VARCHAR, Value("1"),
	    [](ClientContext &context, SetScope scope, Value &parameter) {
		    RequireGlobal("acl_otel_sample_allowed", scope);
		    OtelState::Of(*context.db)->SetSampling(parameter.IsNull() ? string("1") : parameter.ToString());
	    },
	    SetScope::GLOBAL);
	config.AddExtensionOption("acl_otel_resource_attributes",
	                          "acl_otel: extra resource attributes on every export, k=v,k=v", LogicalType::VARCHAR,
	                          Value(""), TransportSet<TransportSetting::RESOURCE_ATTRIBUTES>, SetScope::GLOBAL);
	config.AddExtensionOption(
	    "acl_otel_level_rules",
	    "acl_otel: the audit level per role / subject / issuer / door, a JSON array of rules, first match "
	    "wins, applied when a session opens (R3)",
	    LogicalType::VARCHAR, Value(""),
	    [](ClientContext &context, SetScope scope, Value &parameter) {
		    RequireGlobal("acl_otel_level_rules", scope);
		    // parsed here: a malformed document is refused at the SET, and a good one is live at once
		    OtelState::Of(*context.db)->SetRulesJson(parameter.IsNull() ? string() : parameter.ToString());
	    },
	    SetScope::GLOBAL);
	config.AddExtensionOption(
	    "acl_otel_queue_size",
	    "acl_otel: events queued between the audit thread and the exporter; a full queue "
	    "drops and counts (takes effect at the next acl_otel_start)",
	    LogicalType::BIGINT, Value::BIGINT(10000),
	    [](ClientContext &, SetScope scope, Value &) { RequireGlobal("acl_otel_queue_size", scope); },
	    SetScope::GLOBAL);
	config.AddExtensionOption(
	    "acl_otel_queue_bytes",
	    "acl_otel: bytes the events of one queue (records, spans, and tresor's two) may hold, counted in memory_limit; "
	    "past it the queue drops and counts; 0 = only acl_otel_queue_size bounds it (at the next acl_otel_start)",
	    LogicalType::UBIGINT, Value::UBIGINT(QUEUE_BYTES_DEFAULT),
	    [](ClientContext &, SetScope scope, Value &) { RequireGlobal("acl_otel_queue_bytes", scope); },
	    SetScope::GLOBAL);
	config.AddExtensionOption(
	    "acl_otel_batch_size", "acl_otel: events per export batch (at the next acl_otel_start)", LogicalType::BIGINT,
	    Value::BIGINT(512),
	    [](ClientContext &, SetScope scope, Value &) { RequireGlobal("acl_otel_batch_size", scope); },
	    SetScope::GLOBAL);
	config.AddExtensionOption(
	    "acl_otel_flush_interval",
	    "acl_otel: seconds between exports of a batch that did not fill (at the next "
	    "acl_otel_start)",
	    LogicalType::BIGINT, Value::BIGINT(5),
	    [](ClientContext &, SetScope scope, Value &) { RequireGlobal("acl_otel_flush_interval", scope); },
	    SetScope::GLOBAL);
	config.AddExtensionOption("acl_otel_service_name", "acl_otel: the OTel service.name on every export (spec 002)",
	                          LogicalType::VARCHAR, Value("duckdb-acl"), TransportSet<TransportSetting::SERVICE_NAME>,
	                          SetScope::GLOBAL);

	// spec 007 (§5): the rules a fleet writes once. Naming the table is what turns the reader on;
	// nothing here creates it - acl_otel_create_rules_table() does, when a person runs it.
	config.AddExtensionOption(
	    "acl_otel_rules_table",
	    "acl_otel: the fully qualified table the level rules are read from, e.g. "
	    "'store.acl_otel.level_rules'; '' = no reader at all. acl_otel_level_rules wins while it is set",
	    LogicalType::VARCHAR, Value(""),
	    [](ClientContext &context, SetScope scope, Value &) {
		    RequireGlobal("acl_otel_rules_table", scope);
		    // the reader starts (or stops) on the next start; a SET alone does not open a connection
		    OtelState::Of(*context.db)->StopRulesReader();
	    },
	    SetScope::GLOBAL);
	config.AddExtensionOption(
	    "acl_otel_rules_interval", "acl_otel: seconds between reads of the rules table (spec 007)", LogicalType::BIGINT,
	    Value::BIGINT(30),
	    [](ClientContext &, SetScope scope, Value &) { RequireGlobal("acl_otel_rules_interval", scope); },
	    SetScope::GLOBAL);
	config.AddExtensionOption(
	    "acl_otel_max_rules", "acl_otel: the most rules a read of the table will take", LogicalType::BIGINT,
	    Value::BIGINT(1000),
	    [](ClientContext &, SetScope scope, Value &) { RequireGlobal("acl_otel_max_rules", scope); }, SetScope::GLOBAL);
	// spec 006 (R7.3): strict does not refuse a statement - the base emits after the decision, and
	// nothing can be refused afterwards. It makes `acl_otel.healthy` drop to 0 while events are
	// being lost, which is the signal a deployment drains a node on.
	config.AddExtensionOption(
	    "acl_otel_strict",
	    "acl_otel: report acl_otel.healthy = 0 while this node is losing audit events or is not "
	    "attached to the base's registry; it never refuses a statement (R7.3)",
	    LogicalType::BOOLEAN, Value::BOOLEAN(false),
	    [](ClientContext &, SetScope scope, Value &) { RequireGlobal("acl_otel_strict", scope); }, SetScope::GLOBAL);
	config.AddExtensionOption(
	    "acl_otel_health_window", "acl_otel: seconds a node stays unhealthy after the last lost event (strict mode)",
	    LogicalType::BIGINT, Value::BIGINT(60),
	    [](ClientContext &, SetScope scope, Value &) { RequireGlobal("acl_otel_health_window", scope); },
	    SetScope::GLOBAL);
	// spec 003: the metrics side. The endpoint, protocol, TLS and headers are the logs' (spec 002);
	// what is here is the scrape's own shape - what it exports, how often, and how bounded.
	config.AddExtensionOption(
	    "acl_otel_metrics", "acl_otel: export metrics at all (at the next acl_otel_start)", LogicalType::BOOLEAN,
	    Value::BOOLEAN(true),
	    [](ClientContext &, SetScope scope, Value &) { RequireGlobal("acl_otel_metrics", scope); }, SetScope::GLOBAL);
	config.AddExtensionOption(
	    "acl_otel_metrics_interval", "acl_otel: seconds between metric scrapes (at the next acl_otel_start)",
	    LogicalType::BIGINT, Value::BIGINT(15),
	    [](ClientContext &, SetScope scope, Value &) { RequireGlobal("acl_otel_metrics_interval", scope); },
	    SetScope::GLOBAL);
	config.AddExtensionOption(
	    "acl_otel_histogram_buckets",
	    "acl_otel: the bucket bounds per histogram, a JSON object of instrument -> ascending bounds; "
	    "an instrument it does not name keeps its defaults (at the next acl_otel_start)",
	    LogicalType::VARCHAR, Value(""),
	    [](ClientContext &, SetScope scope, Value &parameter) {
		    RequireGlobal("acl_otel_histogram_buckets", scope);
		    // refused here, at the SET: a bad bound never reaches a running scrape
		    auto histograms = acl_otel::DefaultHistograms();
		    acl_otel::ApplyBucketDocument(histograms, parameter.IsNull() ? string() : parameter.ToString());
	    },
	    SetScope::GLOBAL);
	config.AddExtensionOption(
	    "acl_otel_histogram_sums",
	    "acl_otel: emit the _sum / _count pair beside every histogram, for a backend that cannot "
	    "ingest an OTLP histogram (R2.5)",
	    LogicalType::BOOLEAN, Value::BOOLEAN(true),
	    [](ClientContext &context, SetScope scope, Value &parameter) {
		    RequireGlobal("acl_otel_histogram_sums", scope);
		    OtelState::Of(*context.db)->SetHistogramSums(parameter.IsNull() || parameter.GetValue<bool>());
	    },
	    SetScope::GLOBAL);
	// spec 008: the third signal, off by default (a third exporter nobody asked for is a surprise in
	// somebody's bill). Both take effect at once on the running sink, and are read again at start.
	config.AddExtensionOption(
	    "acl_otel_traces",
	    "acl_otel: which decisions become OTLP spans - 'off', 'linked' (only events carrying a usable "
	    "traceparent, so the span always has a parent and an untraced node costs nothing) or 'all' (every "
	    "recorded decision; without a parent it roots its own trace) (spec 008)",
	    LogicalType::VARCHAR, Value("off"),
	    [](ClientContext &context, SetScope scope, Value &parameter) {
		    RequireGlobal("acl_otel_traces", scope);
		    acl_otel::TraceMode mode;
		    auto text = parameter.IsNull() ? string("off") : parameter.ToString();
		    if (!acl_otel::ParseTraceMode(text, mode)) {
			    throw InvalidInputException("acl_otel_traces accepts 'off', 'linked' or 'all', not '%s'", text);
		    }
		    OtelState::Of(*context.db)->ReconfigureTraces(*context.db, "acl_otel_traces", parameter);
	    },
	    SetScope::GLOBAL);
	// spec 009: the execution profile's two knobs - both transport settings (the record's body and
	// the span's events/children are built by the exporters, rebuilt at the SET)
	config.AddExtensionOption(
	    "acl_otel_profile_plan",
	    "acl_otel: whether a profile's plan travels - in the record's body and as acl.operator span events "
	    "(spec 009); false keeps the per-source rollup and drops the plan, the volume knob",
	    LogicalType::BOOLEAN, Value::BOOLEAN(true), TransportSet<TransportSetting::PROFILE_PLAN>, SetScope::GLOBAL);
	config.AddExtensionOption("acl_otel_profile_spans",
	                          "acl_otel: the plan as child spans of the execution span, one per operator, labelled "
	                          "cumulative_thread_time (spec 009) - opt-in: that number is not an interval",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(false),
	                          TransportSet<TransportSetting::PROFILE_SPANS>, SetScope::GLOBAL);
	config.AddExtensionOption(
	    "acl_otel_session_spans",
	    "acl_otel: also a span per session, from open to close, under the trace the session's own "
	    "record carries (spec 008); a span minutes long is noise under a request, so it is its own switch",
	    LogicalType::BOOLEAN, Value::BOOLEAN(false),
	    [](ClientContext &context, SetScope scope, Value &parameter) {
		    RequireGlobal("acl_otel_session_spans", scope);
		    OtelState::Of(*context.db)->ReconfigureTraces(*context.db, "acl_otel_session_spans", parameter);
	    },
	    SetScope::GLOBAL);
	config.AddExtensionOption(
	    "acl_otel_tresor",
	    "acl_otel: carry tresor's audit (the secrets service's client, duckdb-ext-common TRSA 1) out as OTel "
	    "logs, spans under the caller's trace, and tresor's counters (spec 011); nothing is attached where "
	    "tresor never loads events",
	    LogicalType::BOOLEAN, Value::BOOLEAN(true),
	    [](ClientContext &context, SetScope scope, Value &parameter) {
		    RequireGlobal("acl_otel_tresor", scope);
		    OtelState::Of(*context.db)
		        ->ReconfigureTresor(*context.db, parameter.IsNull() || parameter.GetValue<bool>());
	    },
	    SetScope::GLOBAL);
	// spec 018: the OpenLineage lane. Each takes effect at once on the running sink (the lane is
	// rebuilt), and a new backend gets the static picture again. The key is never a setting: the
	// environment's OPENLINEAGE_API_KEY, or a secret of the node's secrets service named here.
	auto lineage_setting = [&](const char *name, const char *description, const LogicalType &type,
	                           const Value &fallback, set_option_callback_t callback) {
		config.AddExtensionOption(name, description, type, fallback, callback, SetScope::GLOBAL);
	};
	lineage_setting("acl_otel_lineage",
	                "acl_otel: the OpenLineage backend's base URL (Marquez, DataHub, OpenMetadata, ...); '' = the "
	                "OPENLINEAGE_URL environment, and with neither lineage is not exported (spec 018)",
	                LogicalType::VARCHAR, Value(""), LineageSet<LineageSetting::URL>);
	lineage_setting("acl_otel_lineage_endpoint",
	                "acl_otel: the path under the base URL events are POSTed to - Marquez's api/v1/lineage "
	                "(default), DataHub's openapi/openlineage/api/v1/lineage",
	                LogicalType::VARCHAR, Value("api/v1/lineage"), LineageSet<LineageSetting::ENDPOINT>);
	lineage_setting("acl_otel_lineage_timeout", "acl_otel: seconds one POST of a lineage event may take",
	                LogicalType::BIGINT, Value::BIGINT(5), LineageSet<LineageSetting::TIMEOUT>);
	lineage_setting("acl_otel_lineage_physical",
	                "acl_otel: send physical datasets and their edges (default true; the node has its own switch "
	                "too, acl_lineage_physical)",
	                LogicalType::BOOLEAN, Value::BOOLEAN(true), LineageSet<LineageSetting::PHYSICAL>);
	lineage_setting("acl_otel_lineage_secret",
	                "acl_otel: '[service.]name' of an openlineage secret (api_key) in the node's secrets service - "
	                "rotated there, read at use; '' = the OPENLINEAGE_API_KEY environment",
	                LogicalType::VARCHAR, Value(""), LineageSet<LineageSetting::SECRET>);
	lineage_setting("acl_otel_lineage_secret_ttl", "acl_otel: seconds a key read from the secret is reused",
	                LogicalType::BIGINT, Value::BIGINT(300), LineageSet<LineageSetting::SECRET_TTL>);
	lineage_setting("acl_otel_lineage_bootstrap",
	                "acl_otel: on start and on a new backend, ask the node to re-send every definition "
	                "(acl_lineage_resend) so the backend starts with the whole catalog",
	                LogicalType::BOOLEAN, Value::BOOLEAN(true), LineageSet<LineageSetting::BOOTSTRAP>);
	lineage_setting("acl_otel_lineage_queue_size", "acl_otel: lineage events the lane holds before it drops",
	                LogicalType::BIGINT, Value::BIGINT(10000), LineageSet<LineageSetting::QUEUE_SIZE>);
	lineage_setting("acl_otel_lineage_queue_bytes",
	                "acl_otel: bytes the lane's lineage events may hold, counted in memory_limit; 0 = only "
	                "acl_otel_lineage_queue_size bounds it",
	                LogicalType::UBIGINT, Value::UBIGINT(QUEUE_BYTES_DEFAULT), LineageSet<LineageSetting::QUEUE_BYTES>);
	lineage_setting("acl_otel_lineage_batch_size", "acl_otel: lineage events the lane takes per wake",
	                LogicalType::BIGINT, Value::BIGINT(64), LineageSet<LineageSetting::BATCH_SIZE>);
	acl_otel::RegisterLineageSecretType(loader);

	// the opt-in series (R2.3): each takes effect at once, on the running scrape
	auto series_setting = [&](const char *name, const char *description, const LogicalType &type, const Value &fallback,
	                          set_option_callback_t callback) {
		config.AddExtensionOption(name, description, type, fallback, callback, SetScope::GLOBAL);
	};
	series_setting("acl_otel_series",
	               "acl_otel: the high-cardinality series to export, by name and comma separated - "
	               "by_role, by_object, by_subject, by_claim; '' = none (R2.3)",
	               LogicalType::VARCHAR, Value(""), SeriesSet<SeriesSetting::SERIES>);
	series_setting("acl_otel_claim_dimension",
	               "acl_otel: the one claim acl.decisions.by_claim counts by (e.g. 'tenant'); a claim "
	               "value leaves the node only here and only when this names it",
	               LogicalType::VARCHAR, Value(""), SeriesSet<SeriesSetting::CLAIM>);
	series_setting("acl_otel_max_series",
	               "acl_otel: distinct label values per series before the rest fold into 'other' (R2.3)",
	               LogicalType::BIGINT, Value::BIGINT(1000), SeriesSet<SeriesSetting::MAX>);
	series_setting("acl_otel_series_allowlist",
	               "acl_otel: the values kept exact whatever the order of arrival, a JSON object of "
	               "instrument -> values",
	               LogicalType::VARCHAR, Value(""), SeriesSet<SeriesSetting::ALLOWLIST>);

	auto register_scalar = [&](const char *name, const LogicalType &returns, scalar_function_t fn) {
		ScalarFunction function(Identifier(name), {}, returns, std::move(fn));
		// volatile: each call reads the state as it is now; a folded call would answer the plan's moment
		function.SetVolatile();
		function.SetFallible();
		loader.RegisterFunction(function);
	};
	register_scalar("acl_otel_version", LogicalType::VARCHAR, AclOtelVersionFunc);
	register_scalar("acl_otel_status", LogicalType::VARCHAR, AclOtelStatusFunc);
	register_scalar("acl_otel_start", LogicalType::BOOLEAN, AclOtelStartFunc);
	register_scalar("acl_otel_stop", LogicalType::BOOLEAN, AclOtelStopFunc);
	// spec 002: export what is queued now and wait for it (bounded) - before a shutdown, or to see
	// in the status what the collector answered
	register_scalar("acl_otel_flush", LogicalType::BOOLEAN, AclOtelFlushFunc);
	// spec 003: export one metrics tick now, without waiting for the timer
	register_scalar("acl_otel_metrics_flush", LogicalType::BOOLEAN, AclOtelMetricsFlushFunc);
	// spec 008: export the queued spans now and wait for them (bounded); false while traces are off
	register_scalar("acl_otel_traces_flush", LogicalType::BOOLEAN, AclOtelTracesFlushFunc);
	// spec 018: send the queued lineage now and wait for it (bounded); false while lineage is off
	register_scalar("acl_otel_lineage_flush", LogicalType::BOOLEAN, AclOtelLineageFlushFunc);
	// spec 006: what a readiness probe reads, without parsing the status
	register_scalar("acl_otel_healthy", LogicalType::BOOLEAN, AclOtelHealthyFunc);
	// spec 007: the central rules - read now, or create the table an operator will write them into
	register_scalar("acl_otel_rules_refresh", LogicalType::BIGINT, AclOtelRulesRefreshFunc);
	register_scalar("acl_otel_create_rules_table", LogicalType::BOOLEAN, AclOtelCreateRulesTableFunc);

	// R8.1: attached at load, before or after acl - the registry is shared through the cache
	OtelState::Of(db)->Start(db);
	// spec 007: and the central rules, if a table was named before this load (a config file, a
	// second instance in the same process); naming it later starts the reader at the next start
	OtelState::Of(db)->StartRules(db);
}

} // namespace

void LoadAclOtelCore(ExtensionLoader &loader) {
	LoadInternal(loader);
}

#ifndef ACL_OTEL_EMBEDDED
void AclOtelExtension::Load(ExtensionLoader &loader) {
	LoadAclOtelCore(loader);
}

std::string AclOtelExtension::Name() {
	return "acl_otel";
}

std::string AclOtelExtension::Version() const {
#ifdef ACL_OTEL_VERSION_TEXT
	return ACL_OTEL_VERSION_TEXT;
#else
	return "";
#endif
}
#endif

} // namespace duckdb

#ifndef ACL_OTEL_EMBEDDED
extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(acl_otel, loader) {
	duckdb::LoadAclOtelCore(loader);
}
}
#endif
