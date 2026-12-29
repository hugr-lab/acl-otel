// The per-instance state (spec 001, R8): where the sink and the policy live, how they attach to the
// base's registry and detach from it, and what acl_otel_status() reports.

#include "acl_otel.hpp"
#include "acl_otel_metrics.hpp"
#include "acl_otel_otlp.hpp"
#include "acl_otel_version.hpp"
#include "acl_otel_lineage.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/config.hpp"

#include <chrono>
#include <cstdlib>

namespace duckdb {
namespace acl_otel {

namespace {

int64_t NowMicros() {
	return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch())
	    .count();
}

} // namespace

namespace {

string JsonQuote(const string &value) {
	string out = "\"";
	for (auto c : value) {
		switch (c) {
		case '"':
			out += "\\\"";
			break;
		case '\\':
			out += "\\\\";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		case '\t':
			out += "\\t";
			break;
		default:
			if (static_cast<unsigned char>(c) < 0x20) {
				out += StringUtil::Format("\\u%04x", static_cast<int>(static_cast<unsigned char>(c)));
			} else {
				out += c;
			}
		}
	}
	return out + "\"";
}

} // namespace

string SettingString(DatabaseInstance &db, const char *name, const string &fallback) {
	Value value;
	if (db.TryGetCurrentSetting(name, value) && !value.IsNull()) {
		return value.ToString();
	}
	return fallback;
}

int64_t SettingInt64(DatabaseInstance &db, const char *name, int64_t fallback) {
	Value value;
	if (db.TryGetCurrentSetting(name, value) && !value.IsNull()) {
		return value.GetValue<int64_t>();
	}
	return fallback;
}

bool SettingBool(DatabaseInstance &db, const char *name, bool fallback) {
	Value value;
	if (db.TryGetCurrentSetting(name, value) && !value.IsNull()) {
		return value.GetValue<bool>();
	}
	return fallback;
}

//! spec 035: a lane's bytes, and the pool they are counted in - before the lane is fed
template <class LANE>
static void BoundLane(DatabaseInstance &db, const char *setting, LANE &lane) {
	Value value;
	auto bytes = db.TryGetCurrentSetting(setting, value) && !value.IsNull() ? value.GetValue<uint64_t>() : 0;
	lane.Bound(bytes, DBConfig::GetConfig(db).buffer_pool);
}

shared_ptr<OtelState> OtelState::Of(DatabaseInstance &db) {
	return db.GetObjectCache().GetOrCreate<OtelState>(ObjectType());
}

OtelState::~OtelState() {
	Stop();
}

shared_ptr<OtelSink> OtelState::Sink() {
	std::lock_guard<std::mutex> guard(lock);
	return sink;
}

idx_t OtelState::HeldBytes() {
	idx_t bytes = 0;
	if (auto current = Sink()) {
		bytes += current->Records().HeldBytes();
		if (auto spans = current->Traces()) {
			bytes += spans->HeldBytes();
		}
		if (auto lineage = current->Lineage()) {
			bytes += lineage->HeldBytes();
		}
	}
	if (auto current = TresorSink()) {
		bytes += current->Records().HeldBytes();
		if (auto spans = current->Spans()) {
			bytes += spans->HeldBytes();
		}
	}
	return bytes;
}

shared_ptr<OtelPolicy> OtelState::Policy() {
	std::lock_guard<std::mutex> guard(lock);
	return policy;
}

bool OtelState::Attached() {
	std::lock_guard<std::mutex> guard(lock);
	return attached;
}

bool OtelState::Start(DatabaseInstance &db) {
	bool started;
	LineagePlan plan;
	{
		std::lock_guard<std::mutex> guard(lock);
		started = StartLocked(db);
		plan = std::move(pending_lineage);
		pending_lineage = LineagePlan();
	}
	FinishLineage(plan); // spec 018: the waits and the bootstrap after the lock
	if (started && plan.bootstrap) {
		StartBootstrap(db);
	}
	return started;
}

bool OtelState::StartLocked(DatabaseInstance &db) {
	if (attached) {
		return false;
	}
	// the registry: whoever comes first creates it, the base adopts it when it loads (C2) - unless
	// it was stamped with another contract version (C2a: a base built from another acl_audit.hpp
	// created it first): then nothing of ours goes on it, and the status says so
	string why;
	hooks = acl::AuditHooks::Reach(db.GetObjectCache(), why);
	if (!hooks) {
		attach_error = why;
		return false;
	}
	attach_error.clear();
	auto queue = SettingInt64(db, "acl_otel_queue_size", 10000);
	auto batch = SettingInt64(db, "acl_otel_batch_size", 512);
	auto flush = SettingInt64(db, "acl_otel_flush_interval", 5);
	vector<string> names;
	auto exporter = BuildExporter(db, string(), Value(), names);
	header_names = std::move(names);
	sink = make_shared_ptr<OtelSink>(NumericCast<idx_t>(MaxValue<int64_t>(queue, 1)),
	                                 NumericCast<idx_t>(MaxValue<int64_t>(batch, 1)),
	                                 MaxValue<int64_t>(flush, 1) * 1000, std::move(exporter));
	BoundLane(db, "acl_otel_queue_bytes", sink->Records());
	if (!policy) {
		policy = make_shared_ptr<OtelPolicy>();
		policy->SetRules(ParseLevelRules(rules_json));
	}
	// spec 008: the span lane, from the settings as they stand now - read here as well as in the
	// SET, or a value set while the sink was stopped would come back as `off`
	ApplyTraces(db, string(), Value(), *sink);
	// spec 003: the metrics side, when the operator has not turned it off. Its transport is the
	// same endpoint, protocol and headers as the logs'; its timer is its own.
	Value on;
	bool metrics_on = !db.TryGetCurrentSetting("acl_otel_metrics", on) || on.IsNull() || on.GetValue<bool>();
	if (metrics_on) {
		auto histograms = DefaultHistograms();
		ApplyBucketDocument(histograms, SettingString(db, "acl_otel_histogram_buckets", ""));
		metrics = make_shared_ptr<OtelMetrics>(SettingInt64(db, "acl_otel_metrics_interval", 15), std::move(histograms),
		                                       BuildMetricsExporter(db, string(), Value()));
		ApplySeriesSettings(db, *metrics);
		Value sums;
		metrics->SetHistogramSums(!db.TryGetCurrentSetting("acl_otel_histogram_sums", sums) || sums.IsNull() ||
		                          sums.GetValue<bool>());
		// `this` and the instance outlive the scrape by construction: Stop() joins its thread, and
		// ~OtelState calls Stop() before anything of ours is gone. The reader is cleared there too.
		auto *state = this;
		auto *instance = &db;
		metrics->SetSelfMetrics([state, instance]() { return state->SelfMetrics(*instance); });
		sink->SetMetrics(metrics);
		metrics->Start(hooks);
	}
	// spec 018: the lineage lane, before the sink goes on the registry - so the base asks for lineage
	// from its first event - and the bootstrap after it, when a backend is configured
	try {
		pending_lineage = ApplyLineage(db, string(), Value(), *sink);
		lineage_error.clear();
	} catch (std::exception &ex) {
		lineage_error = ErrorData(ex).RawMessage(); // a URL refused at load: no lane, and the status says why
	}
	hooks->AddSink(sink);
	hooks->SetSessionPolicy(policy);
	attached = true;
	AttachTresorLocked(db); // spec 011
	return true;
}

//===--------------------------------------------------------------------===//
// spec 018: the OpenLineage lane
//===--------------------------------------------------------------------===//

//! under `lock`, and never blocking: decides the lane and builds the transport, leaving every wait
//! (a flush, a worker's join, a curl client's teardown) to FinishLineage, after the lock
OtelState::LineagePlan OtelState::ApplyLineage(DatabaseInstance &db, const string &changed, const Value &value,
                                               OtelSink &target) {
	LineagePlan plan;
	auto text = [&](const char *name, const string &fallback) {
		if (changed == name) {
			return value.IsNull() ? fallback : value.ToString();
		}
		return SettingString(db, name, fallback);
	};
	auto number = [&](const char *name, int64_t fallback) {
		if (changed == name) {
			return value.IsNull() ? fallback : value.GetValue<int64_t>();
		}
		return SettingInt64(db, name, fallback);
	};
	auto flag = [&](const char *name, bool fallback) {
		if (changed == name) {
			return value.IsNull() ? fallback : value.GetValue<bool>();
		}
		return SettingBool(db, name, fallback);
	};
	auto base = text("acl_otel_lineage", "");
	if (base.empty()) {
		const char *env = std::getenv("OPENLINEAGE_URL");
		base = env ? string(env) : string();
	}
	if (LineageUrlHasUserinfo(base)) {
		// a credential in a URL would sit in a setting (or the environment's URL) and go out as Basic
		throw InvalidInputException("acl_otel_lineage: the backend's URL carries user:password@ - a credential is "
		                            "never part of a URL here; the key goes in OPENLINEAGE_API_KEY or "
		                            "acl_otel_lineage_secret");
	}
	auto lane = target.Lineage();
	if (base.empty()) {
		target.SetLineage(nullptr);
		plan.ending = std::move(lane);
		plan.retired = std::move(lineage_exporter);
		lineage_url.clear();
		return plan;
	}
	auto url = LineageUrl(base, text("acl_otel_lineage_endpoint", "api/v1/lineage"));
	LineageRenderOptions options;
#ifdef ACL_OTEL_VERSION_TEXT
	options.producer = string("https://github.com/hugr-lab/acl-otel/tree/") + ACL_OTEL_VERSION_TEXT;
#else
	options.producer = "https://github.com/hugr-lab/acl-otel";
#endif
	options.physical = flag("acl_otel_lineage_physical", true);
	if (!lineage_stats) {
		lineage_stats = make_shared_ptr<LineageDeliveryStats>();
	}
	auto exporter = make_shared_ptr<OpenLineageExporter>(
	    url, number("acl_otel_lineage_timeout", 5) * 1000, options,
	    MakeSdkLineagePoster(SettingString(db, "acl_otel_certificate", "")),
	    MakeLineageKeyReader(db.shared_from_this(), text("acl_otel_lineage_secret", ""),
	                         number("acl_otel_lineage_secret_ttl", 300)),
	    lineage_stats);
	if (lane) {
		lane->SetExporter(exporter); // a batch in flight finishes on the transport it started with
	} else {
		auto queue = number("acl_otel_lineage_queue_size", 10000);
		auto batch = number("acl_otel_lineage_batch_size", 64);
		auto flush = SettingInt64(db, "acl_otel_flush_interval", 5);
		lane = make_shared_ptr<LineageQueue>(NumericCast<idx_t>(MaxValue<int64_t>(queue, 1)),
		                                     NumericCast<idx_t>(MaxValue<int64_t>(batch, 1)),
		                                     MaxValue<int64_t>(flush, 1) * 1000, exporter);
		BoundLane(db, "acl_otel_lineage_queue_bytes", *lane);
		target.SetLineage(lane);
	}
	plan.retired = std::move(lineage_exporter);
	lineage_exporter = exporter;
	plan.bootstrap = url != lineage_url && flag("acl_otel_lineage_bootstrap", true);
	lineage_url = url;
	return plan;
}

//! after the lock: a lane that went is flushed (bounded), its transport cancelled - a black-holed
//! backend's retries never hold a stop - and its worker joined; a retired transport is released here
void OtelState::FinishLineage(LineagePlan &plan) {
	if (plan.ending) {
		plan.ending->FlushNow();
		if (plan.retired) {
			plan.retired->Cancel();
		}
		plan.ending->Stop();
	}
	plan.ending.reset();
	plan.retired.reset();
}

void OtelState::ReconfigureLineage(DatabaseInstance &db, const string &changed, const Value &value) {
	LineagePlan plan;
	{
		std::lock_guard<std::mutex> guard(lock);
		if (!sink) {
			return; // stopped: Start reads the settings again
		}
		plan = ApplyLineage(db, changed, value, *sink); // may throw: the SET is then refused
	}
	FinishLineage(plan);
	if (plan.bootstrap) {
		StartBootstrap(db);
	}
}

bool OtelState::FlushLineage() {
	shared_ptr<OtelSink> current;
	{
		std::lock_guard<std::mutex> guard(lock);
		current = sink;
	}
	auto lane = current ? current->Lineage() : nullptr;
	return lane && lane->FlushNow();
}

void OtelState::JoinBootstrap() {
	std::lock_guard<std::mutex> guard(bootstrap_lock);
	JoinBootstrapLocked();
}

void OtelState::JoinBootstrapLocked() {
	if (!bootstrap_worker.joinable()) {
		return;
	}
	{
		std::lock_guard<std::mutex> guard(bootstrap_status->lock);
		bootstrap_status->stop = true;
	}
	bootstrap_status->wake.notify_all();
	if (bootstrap_worker.get_id() == std::this_thread::get_id()) {
		bootstrap_worker.detach(); // the instance's teardown ran on the bootstrap itself: it ends by itself
	} else {
		bootstrap_worker.join();
	}
}

string OtelState::BootstrapText() {
	shared_ptr<BootstrapStatus> status;
	{
		std::lock_guard<std::mutex> guard(bootstrap_lock);
		status = bootstrap_status;
	}
	std::lock_guard<std::mutex> guard(status->lock);
	return status->text;
}

//! The base's own re-send, until it can answer: at load acl may not be loaded yet, its policy
//! catalog not chosen, its lineage not switched on - a node's bootstrap script does those after the
//! LOADs. Tried every 5 s for 5 minutes; then the status says it gave up (`acl_lineage_resend()` by
//! hand does the same). The thread holds the instance only while it asks.
void OtelState::StartBootstrap(DatabaseInstance &db) {
	std::lock_guard<std::mutex> guard(bootstrap_lock);
	JoinBootstrapLocked();
	auto status = make_shared_ptr<BootstrapStatus>();
	status->text = "running";
	bootstrap_status = status;
	weak_ptr<DatabaseInstance> weak = db.shared_from_this();
	bootstrap_worker = std::thread([status, weak]() {
		auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
		string waiting;
		for (;;) {
			string outcome;
			bool done = false;
			{
				auto instance = weak.lock();
				if (!instance) {
					return;
				}
				try {
					// a service connection of the node: the operator's (acl_lineage_resend is never a
					// principal's)
					Connection con(*instance);
					// the node's own answer (duckdb-acl spec 112): `on` needs the level AND a namespace - with
					// none the node sends nothing, and a resend would only say how many it did not send
					auto state = con.Query("SELECT acl_lineage_status()");
					string lineage = state->HasError() ? string() : state->Collection().GetValue(0, 0).ToString();
					if (state->HasError()) {
						waiting = "acl is not loaded";
					} else if (lineage == "off") {
						waiting = "acl_lineage_level is off";
					} else if (lineage != "on") {
						waiting = lineage; // `no namespace: …`
					} else {
						auto result = con.Query("SELECT acl_lineage_resend()");
						if (!result->HasError()) {
							outcome = "sent " + result->Collection().GetValue(0, 0).ToString();
							done = true;
						} else if (result->GetError().find("policy catalog") != string::npos) {
							waiting = "no policy catalog yet";
						} else {
							outcome = "error: " + result->GetError();
							done = true;
						}
					}
				} catch (std::exception &ex) {
					outcome = "error: " + ErrorData(ex).RawMessage();
					done = true;
				}
			}
			std::unique_lock<std::mutex> guard(status->lock);
			if (done) {
				status->text = outcome;
				return;
			}
			if (std::chrono::steady_clock::now() >= deadline) {
				status->text = "gave up: " + waiting;
				return;
			}
			status->text = "waiting: " + waiting;
			if (status->wake.wait_for(guard, std::chrono::seconds(5), [&]() { return status->stop; })) {
				return;
			}
		}
	});
}

//===--------------------------------------------------------------------===//
// spec 011: tresor's audit
//===--------------------------------------------------------------------===//

void OtelState::AttachTresorLocked(DatabaseInstance &db) {
	if (tresor_sink || !SettingBool(db, "acl_otel_tresor", true)) {
		return;
	}
	string why;
	auto registry = tresor::TresorAuditHooks::Reach(db.GetObjectCache(), why);
	if (!registry) {
		tresor_error = why; // another TRSA or hooks base version: nothing of ours goes on it
		return;
	}
	tresor_error.clear();
	auto queue = SettingInt64(db, "acl_otel_queue_size", 10000);
	auto batch = SettingInt64(db, "acl_otel_batch_size", 512);
	auto flush = SettingInt64(db, "acl_otel_flush_interval", 5);
	auto sink_now = make_shared_ptr<TresorOtelSink>(
	    NumericCast<idx_t>(MaxValue<int64_t>(queue, 1)), NumericCast<idx_t>(MaxValue<int64_t>(batch, 1)),
	    MaxValue<int64_t>(flush, 1) * 1000, BuildTresorExporter(db, string(), Value()));
	BoundLane(db, "acl_otel_queue_bytes", sink_now->Records());
	ApplyTresorSpans(db, string(), Value(), *sink_now);
	registry->AddSink(sink_now);
	tresor_hooks = std::move(registry);
	tresor_sink = std::move(sink_now);
}

shared_ptr<TresorOtelSink> OtelState::DetachTresorLocked() {
	auto ending = std::move(tresor_sink);
	if (ending && tresor_hooks) {
		tresor_hooks->RemoveSink(ending);
	}
	return ending;
}

void OtelState::RetireTresor(TresorOtelSink &ending) {
	ending.Flush();
	ending.Stop(); // tresor may call OnEvent once more: the stopped lanes drop and count
	auto losses = [](EventQueueOf<tresor::TresorAuditEvent> &lane) {
		return lane.stats.dropped_queue.load() + lane.stats.dropped_no_exporter.load() +
		       lane.stats.export_errors.load();
	};
	int64_t lost = losses(ending.Records());
	auto lane = ending.Spans();
	if (lane) {
		lost += losses(*lane);
	}
	std::lock_guard<std::mutex> guard(lock);
	retired_tresor_losses += lost;
}

void OtelState::ReconfigureTresor(DatabaseInstance &db, bool on) {
	shared_ptr<TresorOtelSink> ending;
	{
		std::lock_guard<std::mutex> guard(lock);
		if (!attached) {
			return; // Start reads the setting
		}
		if (on) {
			AttachTresorLocked(db);
			return;
		}
		tresor_error.clear();
		ending = DetachTresorLocked();
	}
	if (ending) {
		RetireTresor(*ending);
	}
}

string OtelState::TresorError() {
	std::lock_guard<std::mutex> guard(lock);
	return tresor_error;
}

shared_ptr<TresorOtelSink> OtelState::TresorSink() {
	std::lock_guard<std::mutex> guard(lock);
	return tresor_sink;
}

void OtelState::ApplyTresorSpans(DatabaseInstance &db, const string &changed, const Value &value,
                                 TresorOtelSink &target) {
	auto mode_text = changed == "acl_otel_traces" ? (value.IsNull() ? string("off") : value.ToString())
	                                              : SettingString(db, "acl_otel_traces", "off");
	TraceMode mode;
	if (!ParseTraceMode(mode_text, mode)) {
		return; // ApplyTraces refuses the value for both
	}
	auto lane = target.Spans();
	if (mode == TraceMode::OFF) {
		// tresor's spans exist only under a caller's trace, so `linked` and `all` both take them
		target.SetSpans(nullptr);
		if (lane) {
			lane->FlushNow();
			lane->Stop();
			auto lost = lane->stats.dropped_queue.load() + lane->stats.dropped_no_exporter.load() +
			            lane->stats.export_errors.load();
			std::lock_guard<std::mutex> guard(lock);
			retired_tresor_losses += lost;
		}
		return;
	}
	if (!lane) {
		auto queue = SettingInt64(db, "acl_otel_queue_size", 10000);
		auto batch = SettingInt64(db, "acl_otel_batch_size", 512);
		auto flush = SettingInt64(db, "acl_otel_flush_interval", 5);
		lane = make_shared_ptr<TresorQueue>(
		    NumericCast<idx_t>(MaxValue<int64_t>(queue, 1)), NumericCast<idx_t>(MaxValue<int64_t>(batch, 1)),
		    MaxValue<int64_t>(flush, 1) * 1000, BuildTresorTraceExporter(db, changed, value));
		BoundLane(db, "acl_otel_queue_bytes", *lane);
		target.SetSpans(lane);
	}
}

//! spec 007: the reader runs only when a table is named, and reads once at once so a node that just
//! started is not a whole interval behind the fleet
void OtelState::StartRules(DatabaseInstance &db) {
	auto table = SettingString(db, "acl_otel_rules_table", "");
	StringUtil::Trim(table);
	if (table.empty()) {
		StopRulesReader();
		return;
	}
	try {
		RefreshRules(db);
	} catch (std::exception &) {
		// the status carries the reason; the reader will try again on its own clock
	}
	StartRulesReader(db);
}

//! `acl_otel_series` / `_claim_dimension` / `_max_series` / `_series_allowlist` in one place: the
//! opt-in series of R2.3, rebuilt whenever one of them changes.
void OtelState::ApplySeriesSettings(DatabaseInstance &db, OtelMetrics &target) {
	ReconfigureSeries(db, string(), Value(), target);
}

//! the settings as they will be after this SET (a callback runs before the value is stored), on the
//! running scrape - the series are rebuilt, so what was counted under the old shape is dropped and
//! the status says how many series there are now
void OtelState::ReconfigureSeries(DatabaseInstance &db, const string &changed, const Value &value) {
	shared_ptr<OtelMetrics> current;
	{
		std::lock_guard<std::mutex> guard(lock);
		current = metrics;
	}
	if (current) {
		ReconfigureSeries(db, changed, value, *current);
	}
}

void OtelState::ReconfigureSeries(DatabaseInstance &db, const string &changed, const Value &value,
                                  OtelMetrics &target) {
	auto text = [&](const char *setting, const char *fallback) {
		if (changed == setting) {
			return value.IsNull() ? string() : value.ToString();
		}
		return SettingString(db, setting, fallback);
	};
	auto names = StringUtil::Split(text("acl_otel_series", ""), ',');
	for (auto &name : names) {
		StringUtil::Trim(name);
	}
	auto claim = text("acl_otel_claim_dimension", "");
	auto cap = changed == "acl_otel_max_series" ? (value.IsNull() ? 1000 : value.GetValue<int64_t>())
	                                            : SettingInt64(db, "acl_otel_max_series", 1000);
	target.SetSeries(names, claim, NumericCast<idx_t>(MaxValue<int64_t>(cap, 1)),
	                 ParseSeriesAllowlist(text("acl_otel_series_allowlist", "")));
}

void OtelState::SetHistogramSums(bool on) {
	shared_ptr<OtelMetrics> current;
	{
		std::lock_guard<std::mutex> guard(lock);
		current = metrics;
	}
	if (current) {
		current->SetHistogramSums(on);
	}
}

//! R7.2: the extension's own numbers as metric points. Read from the sink and the scrape, named
//! `acl_otel.` so a dashboard never confuses the node's numbers with its reporter's.
vector<MetricPoint> OtelState::SelfMetrics(DatabaseInstance &db) {
	shared_ptr<OtelSink> current;
	shared_ptr<OtelMetrics> scrape;
	bool is_attached;
	{
		std::lock_guard<std::mutex> guard(lock);
		current = sink;
		scrape = metrics;
		is_attached = attached;
	}
	vector<MetricPoint> points;
	auto counter = [&](const char *name, int64_t value, const Labels &labels, const char *description) {
		points.push_back(MetricPoint {name, labels, value, true, "1", description});
	};
	// A gauge's unit is never "1": the OpenTelemetry-to-Prometheus convention turns that into
	// `<name>_ratio`, and none of these is a ratio (the base learned the same on spec 069). A UCUM
	// annotation is dimensionless and adds no suffix; an empty unit is the answer where the number is
	// a flag. The counters above keep "1" - a monotonic sum gets `_total` from the same convention.
	auto gauge = [&](const char *name, int64_t value, const char *unit, const char *description) {
		points.push_back(MetricPoint {name, {}, value, false, unit, description});
	};
	if (current) {
		auto &stats = current->stats;
		counter("acl_otel.received", stats.received.load(), {}, "audit events this sink was handed");
		counter("acl_otel.exported", stats.exported.load(), {}, "audit events a backend received");
		counter("acl_otel.dropped", stats.dropped_queue.load(), {{"why", "queue"}}, "audit events lost, by why");
		counter("acl_otel.dropped", stats.dropped_no_exporter.load(), {{"why", "no_exporter"}},
		        "audit events lost, by why");
		counter("acl_otel.dropped", stats.export_errors.load(), {{"why", "export_error"}}, "audit events lost, by why");
		counter("acl_otel.dropped", stats.sampled.load(), {{"why", "sampled"}},
		        "audit events not exported by policy (spec 005), counted apart from a loss");
		counter("acl_otel.export_errors", stats.exported_batches_failed.load(), {}, "batches a backend refused");
		gauge("acl_otel.queue_fill", NumericCast<int64_t>(current->QueueFill()), "{event}",
		      "events waiting to be exported");
	}
	// spec 008: the span lane's numbers, named apart; `unsampled` is the caller's decision, not a loss
	auto lane = current ? current->Traces() : nullptr;
	if (lane) {
		auto &spans = lane->stats;
		counter("acl_otel.spans.exported", spans.exported.load(), {}, "spans a backend received");
		counter("acl_otel.spans.dropped", spans.dropped_queue.load(), {{"why", "queue"}}, "spans lost, by why");
		counter("acl_otel.spans.dropped", spans.dropped_no_exporter.load(), {{"why", "no_exporter"}},
		        "spans lost, by why");
		counter("acl_otel.spans.dropped", spans.export_errors.load(), {{"why", "export_error"}}, "spans lost, by why");
		counter("acl_otel.spans.dropped", spans.unsampled.load(), {{"why", "unsampled"}},
		        "spans not built because the caller's traceparent said the trace is not recorded (spec 008), "
		        "counted apart from a loss");
		gauge("acl_otel.spans.queue_fill", NumericCast<int64_t>(lane->QueueFill()), "{span}",
		      "spans waiting to be exported");
	}
	if (scrape) {
		counter("acl_otel.metrics_ticks", scrape->stats.ticks.load(), {}, "metric scrapes attempted");
		counter("acl_otel.metrics_errors", scrape->stats.export_errors.load(), {}, "metric scrapes a backend refused");
	}
	// spec 011: tresor's own counters, by the names tresor gives them (bounded attributes, its R7), and
	// our lanes' numbers for its events
	shared_ptr<tresor::TresorAuditHooks> tresor_registry;
	shared_ptr<TresorOtelSink> tresor_now;
	{
		std::lock_guard<std::mutex> guard(lock);
		tresor_registry = tresor_hooks;
		tresor_now = tresor_sink;
	}
	if (tresor_registry && tresor_now) {
		for (auto &metric : tresor_registry->GetCounters().Snapshot()) {
			points.push_back(MetricPoint {metric.name, metric.attributes, metric.value, true,
			                              metric.unit.empty() ? string("1") : metric.unit, metric.description});
		}
		auto &records = tresor_now->Records().stats;
		counter("acl_otel.tresor.received", tresor_now->received.load(), {},
		        "tresor audit events this sink was handed");
		counter("acl_otel.tresor.exported", records.exported.load(), {}, "tresor audit records a backend received");
		counter("acl_otel.tresor.dropped", records.dropped_queue.load(), {{"why", "queue"}},
		        "tresor audit records lost, by why");
		counter("acl_otel.tresor.dropped", records.dropped_no_exporter.load(), {{"why", "no_exporter"}},
		        "tresor audit records lost, by why");
		counter("acl_otel.tresor.dropped", records.export_errors.load(), {{"why", "export_error"}},
		        "tresor audit records lost, by why");
		auto lane = tresor_now->Spans();
		if (lane) {
			counter("acl_otel.tresor.spans.exported", lane->stats.exported.load(), {},
			        "tresor spans a backend received");
			counter("acl_otel.tresor.spans.dropped",
			        lane->stats.dropped_queue.load() + lane->stats.export_errors.load() +
			            lane->stats.dropped_no_exporter.load(),
			        {{"why", "lost"}}, "tresor spans lost");
			counter("acl_otel.tresor.spans.dropped", lane->stats.unsampled.load(), {{"why", "unsampled"}},
			        "tresor spans not built because the caller's trace is not recorded");
		}
	}
	gauge("acl_otel.queue_held", NumericCast<int64_t>(HeldBytes()), "By",
	      "bytes the events of every queue hold, counted in memory_limit (spec 035)");
	gauge("acl_otel.tresor.attached", tresor_now ? 1 : 0, "",
	      "1 while this extension is on tresor's audit registry (spec 011)");
	gauge("acl_otel.attached", is_attached ? 1 : 0, "", "1 while this extension is on the base's audit registry");
	gauge("acl_otel.healthy", Healthy(db) ? 1 : 0, "",
	      "0 while acl_otel_strict is on and this node is losing events, or is not attached (R7.3)");
	return points;
}

//! R7.3: strict is what gives the gauge teeth. Without it a node is always healthy - an operator who
//! did not ask for the signal is not given an alert.
bool OtelState::Healthy(DatabaseInstance &db) {
	Value strict;
	bool is_strict = db.TryGetCurrentSetting("acl_otel_strict", strict) && !strict.IsNull() && strict.GetValue<bool>();
	if (!is_strict) {
		return true;
	}
	shared_ptr<OtelSink> current;
	bool is_attached;
	{
		std::lock_guard<std::mutex> guard(lock);
		current = sink;
		is_attached = attached;
	}
	if (!is_attached || !current) {
		return false; // nothing is being delivered at all
	}
	shared_ptr<OtelMetrics> scrape;
	{
		std::lock_guard<std::mutex> guard(lock);
		scrape = metrics;
	}
	// What a policy leaves out (spec 005's sampling) is not a loss; an audit event that was recorded
	// and never delivered is - whether the queue was full, nothing was configured to send it, or a
	// backend refused the batch. A metric scrape a backend refused counts too: the node's numbers
	// did not arrive either. A scrape that had no endpoint to send to does NOT - a quiet node with
	// no endpoint has lost nothing.
	auto &stats = current->stats;
	auto drops = stats.dropped_queue.load() + stats.dropped_no_exporter.load() + stats.export_errors.load();
	if (scrape) {
		drops += scrape->stats.export_errors.load();
	}
	// spec 008: a span the operator turned on and that did not arrive is a loss of the same kind;
	// one the caller's flags kept out is not
	auto lane = current->Traces();
	if (lane) {
		auto &spans = lane->stats;
		drops += spans.dropped_queue.load() + spans.dropped_no_exporter.load() + spans.export_errors.load();
	}
	// spec 011: tresor's records and spans that did not arrive are losses of the same kind
	auto tresor_now = TresorSink();
	if (tresor_now) {
		auto &records = tresor_now->Records().stats;
		drops += records.dropped_queue.load() + records.dropped_no_exporter.load() + records.export_errors.load();
		auto tresor_lane = tresor_now->Spans();
		if (tresor_lane) {
			auto &spans = tresor_lane->stats;
			drops += spans.dropped_queue.load() + spans.dropped_no_exporter.load() + spans.export_errors.load();
		}
	}
	auto window = SettingInt64(db, "acl_otel_health_window", 60);
	std::lock_guard<std::mutex> guard(lock);
	drops += retired_span_losses + retired_tresor_losses;
	return !health.Losing(drops, NowMicros(), window);
}

bool OtelState::FlushMetrics() {
	shared_ptr<OtelMetrics> current;
	shared_ptr<acl::AuditHooks> registry;
	{
		std::lock_guard<std::mutex> guard(lock);
		current = metrics;
		registry = hooks;
	}
	return current && registry && current->TickNow(*registry);
}

bool OtelState::FlushTraces() {
	shared_ptr<OtelSink> current;
	{
		std::lock_guard<std::mutex> guard(lock);
		current = sink;
	}
	auto lane = current ? current->Traces() : nullptr;
	bool flushed = lane && lane->FlushNow();
	auto tresor_now = TresorSink();
	auto tresor_lane = tresor_now ? tresor_now->Spans() : nullptr;
	if (tresor_lane) {
		flushed = tresor_lane->FlushNow() && flushed; // spec 013: tresor's spans drain with acl's
	}
	return flushed;
}

//! spec 008: `acl_otel_traces` and `acl_otel_session_spans` as they will be after this SET, on the
//! running sink. `off` flushes what is queued (bounded) and tears the lane down; a mode builds the
//! lane when there is none - its transport from the records' settings, its queue sized like theirs
//! (R10.3) - or retunes a lane that exists.
void OtelState::ApplyTraces(DatabaseInstance &db, const string &changed, const Value &value, OtelSink &target) {
	auto mode_text = changed == "acl_otel_traces" ? (value.IsNull() ? string("off") : value.ToString())
	                                              : SettingString(db, "acl_otel_traces", "off");
	TraceMode mode;
	if (!ParseTraceMode(mode_text, mode)) {
		throw InvalidInputException("acl_otel_traces accepts 'off', 'linked' or 'all', not '%s'", mode_text);
	}
	bool session_spans = changed == "acl_otel_session_spans" ? (!value.IsNull() && value.GetValue<bool>())
	                                                         : SettingBool(db, "acl_otel_session_spans", false);
	auto lane = target.Traces();
	if (mode == TraceMode::OFF) {
		target.SetTraces(nullptr, mode, session_spans);
		if (lane) {
			lane->FlushNow(); // what was queued leaves, or is counted; then the worker is joined
			lane->Stop();
			RetireLane(*lane);
		}
		return;
	}
	if (!lane) {
		auto queue = SettingInt64(db, "acl_otel_queue_size", 10000);
		auto batch = SettingInt64(db, "acl_otel_batch_size", 512);
		auto flush = SettingInt64(db, "acl_otel_flush_interval", 5);
		lane = make_shared_ptr<EventQueue>(NumericCast<idx_t>(MaxValue<int64_t>(queue, 1)),
		                                   NumericCast<idx_t>(MaxValue<int64_t>(batch, 1)),
		                                   MaxValue<int64_t>(flush, 1) * 1000, BuildTraceExporter(db, changed, value));
		BoundLane(db, "acl_otel_queue_bytes", *lane);
	}
	target.SetTraces(lane, mode, session_spans);
}

//! a lane's losses outlive it: strict health (R7.3) judges a running total, and a lane rebuilt at
//! zero would leave the node "healthy" until the new losses out-counted the old ones
void OtelState::RetireLane(EventQueue &lane) {
	auto &spans = lane.stats;
	auto losses = spans.dropped_queue.load() + spans.dropped_no_exporter.load() + spans.export_errors.load();
	std::lock_guard<std::mutex> guard(lock);
	retired_span_losses += losses;
}

void OtelState::ReconfigureTraces(DatabaseInstance &db, const string &changed, const Value &value) {
	shared_ptr<OtelSink> current;
	{
		std::lock_guard<std::mutex> guard(lock);
		current = sink;
	}
	if (!current) {
		return; // stopped: Start reads the settings again
	}
	ApplyTraces(db, changed, value, *current);
	auto tresor_now = TresorSink();
	if (tresor_now) {
		ApplyTresorSpans(db, changed, value, *tresor_now); // spec 011: tresor's spans ride the same switch
	}
}

bool OtelState::Stop() {
	StopRulesReader(); // first: a thread that queries a database must never outlive the database
	JoinBootstrap();   // spec 018: the same rule
	shared_ptr<OtelSink> ending;
	shared_ptr<OtelMetrics> ending_metrics;
	shared_ptr<TresorOtelSink> ending_tresor;
	shared_ptr<OpenLineageExporter> ending_lineage;
	{
		std::lock_guard<std::mutex> guard(lock);
		if (!attached) {
			return false;
		}
		attached = false;
		if (hooks) {
			hooks->RemoveSink(sink);
			hooks->SetSessionPolicy(nullptr);
		}
		ending = std::move(sink);
		if (metrics) {
			ending_metrics = std::move(metrics);
		}
		ending_tresor = DetachTresorLocked();         // spec 011
		ending_lineage = std::move(lineage_exporter); // spec 018: a restart is a new backend, bootstrapped again
		lineage_url.clear();
	}
	if (ending_tresor) {
		RetireTresor(*ending_tresor);
	}
	if (ending_metrics) {
		ending_metrics->Stop();                  // outside the lock: its thread may be mid-export
		ending_metrics->SetSelfMetrics(nullptr); // nothing of ours is read after this point
	}
	// outside the lock: the worker may be mid-export, and Stop waits for it
	if (ending) {
		ending->Flush();
		if (ending_lineage) {
			ending_lineage->Cancel(); // spec 018: what the flush could not send is not waited for
		}
		ending->Stop();
		auto lane = ending->Traces();
		if (lane) {
			RetireLane(*lane);
		}
	}
	return true;
}

string OtelState::AttachError() {
	std::lock_guard<std::mutex> guard(lock);
	return attach_error;
}

bool OtelState::Flush() {
	shared_ptr<OtelSink> current;
	shared_ptr<TresorOtelSink> tresor_now;
	{
		std::lock_guard<std::mutex> guard(lock);
		if (!attached) {
			return false;
		}
		current = sink;
		tresor_now = tresor_sink;
	}
	bool flushed = current && current->FlushNow();
	if (tresor_now) {
		// spec 013: tresor's records drain with acl's, so a status read after the flush counts them sent
		flushed = tresor_now->Records().FlushNow() && flushed;
	}
	return flushed;
}

void OtelState::SetRulesJson(const string &json) {
	auto rules = ParseLevelRules(json); // refused here, at the SET, never at a session open
	std::lock_guard<std::mutex> guard(lock);
	rules_json = json;
	if (!policy) {
		policy = make_shared_ptr<OtelPolicy>();
	}
	policy->SetRules(std::move(rules));
}

//! spec 007: the central table, read on a connection of ours. A failed or malformed read leaves the
//! rules exactly as they were - a fleet's configuration mistake must never quietly switch a node's
//! auditing off - and says what happened in the status.
idx_t OtelState::RefreshRules(DatabaseInstance &db) {
	auto table = SettingString(db, "acl_otel_rules_table", "");
	StringUtil::Trim(table);
	if (table.empty()) {
		std::lock_guard<std::mutex> guard(lock);
		rules_error.clear();
		return rules_in_force;
	}
	auto cap = MaxValue<int64_t>(SettingInt64(db, "acl_otel_max_rules", 1000), 1);
	// the table is the operator's own name, not a principal's input: quoted as an identifier path so
	// a name with a dot or a space still reads, and never concatenated from anything an event carried
	string columns = "seq, role, subject, issuer, door, level";
	string tail = " FROM " + table + " ORDER BY seq LIMIT " + std::to_string(cap + 1);
	Connection con(db);
	// spec 009: the `profile` column is optional - a table created before it, or without it, still
	// reads, and its rules then decide the audit level only
	bool with_profile = true;
	auto result = con.Query("SELECT " + columns + ", profile" + tail);
	if (result->HasError()) {
		with_profile = false;
		result = con.Query("SELECT " + columns + tail);
	}
	if (result->HasError()) {
		std::lock_guard<std::mutex> guard(lock);
		rules_error = result->GetError();
		throw InvalidInputException("acl_otel: the rules table could not be read: %s", rules_error);
	}
	vector<LevelRule> parsed;
	string trouble;
	auto text = [](const Value &value) {
		return value.IsNull() ? string() : value.ToString();
	};
	// the rows built once: since duckdb's ResultFormat a result has no GetValue of its own, and
	// Collection().GetValue rebuilds every row on each call
	auto rows = result->Collection().GetRows();
	for (idx_t row = 0; row < result->RowCount(); row++) {
		if (parsed.size() >= NumericCast<idx_t>(cap)) {
			trouble = "the rules table holds more than acl_otel_max_rules (" + std::to_string(cap) + ") rows";
			break;
		}
		auto seq = rows.GetValue(0, row);
		try {
			parsed.push_back(RuleFromRow(text(rows.GetValue(1, row)), text(rows.GetValue(2, row)),
			                             text(rows.GetValue(3, row)), text(rows.GetValue(4, row)),
			                             text(rows.GetValue(5, row)),
			                             seq.IsNull() ? NumericCast<int64_t>(row) : seq.GetValue<int64_t>(),
			                             with_profile ? text(rows.GetValue(6, row)) : string()));
		} catch (std::exception &ex) {
			trouble = ErrorData(ex).RawMessage();
			break;
		}
	}
	if (!trouble.empty()) {
		std::lock_guard<std::mutex> guard(lock);
		rules_error = trouble;
		throw InvalidInputException("acl_otel: %s", trouble);
	}
	auto count = parsed.size();
	{
		std::lock_guard<std::mutex> guard(lock);
		rules_error.clear();
		rules_read_us = NowMicros();
		rules_in_force = count;
		// the JSON setting wins while it is set (§5): the table is read, kept, and not applied
		if (!rules_json.empty() && rules_json != "[]") {
			return count;
		}
		if (!policy) {
			policy = make_shared_ptr<OtelPolicy>();
		}
		policy->SetRules(std::move(parsed));
	}
	return count;
}

string OtelState::RulesSource(DatabaseInstance &db) {
	{
		std::lock_guard<std::mutex> guard(lock);
		if (!rules_json.empty() && rules_json != "[]") {
			return "setting";
		}
	}
	auto table = SettingString(db, "acl_otel_rules_table", "");
	StringUtil::Trim(table);
	return table.empty() ? "none" : "table";
}

void OtelState::StartRulesReader(DatabaseInstance &db) {
	{
		std::lock_guard<std::mutex> guard(lock);
		if (rules_worker.joinable()) {
			return;
		}
		rules_stopping = false;
	}
	auto *instance = &db; // outlives the thread: StopRulesReader joins it, and ~OtelState calls it
	rules_worker = std::thread([this, instance] { ReadRules(*instance); });
}

void OtelState::StopRulesReader() {
	{
		std::lock_guard<std::mutex> guard(lock);
		if (rules_stopping) {
			return;
		}
		rules_stopping = true;
	}
	rules_wake.notify_all();
	if (rules_worker.joinable()) {
		rules_worker.join();
	}
}

void OtelState::ReadRules(DatabaseInstance &db) {
	std::unique_lock<std::mutex> guard(lock);
	while (!rules_stopping) {
		auto seconds = MaxValue<int64_t>(SettingInt64(db, "acl_otel_rules_interval", 30), 1);
		rules_wake.wait_for(guard, std::chrono::seconds(seconds), [this] { return rules_stopping; });
		if (rules_stopping) {
			return;
		}
		guard.unlock();
		try {
			RefreshRules(db);
		} catch (std::exception &) {
			// the status already carries the reason; a reader that throws is a reader that stops
		}
		guard.lock();
	}
}

void OtelState::SetSampling(const string &document) {
	auto sampler = make_shared_ptr<Sampler>(document); // refused here, at the SET, never on an event
	shared_ptr<OtelSink> current;
	{
		std::lock_guard<std::mutex> guard(lock);
		sampling_document = document;
		current = sink;
	}
	if (current) {
		current->SetSampler(std::move(sampler));
	}
}

//! spec 002: an OTLP transport when an endpoint is configured - by a setting, or by the standard
//! environment alone (a container that sets OTEL_EXPORTER_OTLP_ENDPOINT exports without a SET);
//! otherwise the stand-in that counts. The SDK's own default (localhost:4318) is deliberately NOT
//! an endpoint: nothing configured means nothing exported, said so.
namespace {

//! The settings as they will be after this SET: a callback runs BEFORE the value is stored, so the
//! one being set is handed in explicitly. Shared by both transports.
OtlpConfig ConfigAfter(DatabaseInstance &db, const string &changed, const Value &value) {
	auto config = OtlpConfig::From(db);
	auto text = [&](const string &name, string &field) {
		if (changed == name) {
			field = value.IsNull() ? string() : value.ToString();
		}
	};
	text("acl_otel_endpoint", config.endpoint);
	text("acl_otel_protocol", config.protocol);
	text("acl_otel_certificate", config.certificate);
	text("acl_otel_service_name", config.service_name);
	text("acl_otel_resource_attributes", config.resource_attributes);
	if (changed == "acl_otel_claim_attributes") {
		config.claim_attributes = ParseClaimAttributes(value.IsNull() ? string() : value.ToString());
	}
	if (changed == "acl_otel_timeout") {
		config.timeout_s = value.IsNull() ? 0 : value.GetValue<int64_t>();
	}
	if (changed == "acl_otel_insecure") {
		config.insecure = !value.IsNull() && value.GetValue<bool>();
	}
	if (changed == "acl_otel_profile_plan") {
		config.profile_plan = value.IsNull() || value.GetValue<bool>();
	}
	if (changed == "acl_otel_profile_spans") {
		config.profile_spans = !value.IsNull() && value.GetValue<bool>();
	}
	return config;
}

//! an endpoint from a setting, or from the standard environment alone (a container that sets
//! OTEL_EXPORTER_OTLP_ENDPOINT exports without a SET). The SDK's own default (localhost:4318) is
//! deliberately NOT an endpoint: nothing configured means nothing exported, said so.
bool HaveEndpoint(const OtlpConfig &config, const char *signal_variable) {
	if (!config.endpoint.empty()) {
		return true;
	}
	for (auto name : {"OTEL_EXPORTER_OTLP_ENDPOINT", signal_variable}) {
		const char *env = std::getenv(name);
		if (env && *env) {
			return true;
		}
	}
	return false;
}

} // namespace

shared_ptr<Exporter> OtelState::BuildExporter(DatabaseInstance &db, const string &changed, const Value &value,
                                              vector<string> &names) {
	auto config = ConfigAfter(db, changed, value);
	names.clear();
	if (!HaveEndpoint(config, "OTEL_EXPORTER_OTLP_LOGS_ENDPOINT")) {
		return make_shared_ptr<NoneExporter>();
	}
	auto exporter = make_shared_ptr<OtlpExporter>(config);
	names = exporter->HeaderNames();
	return exporter;
}

//! spec 003: the same endpoint, protocol, TLS and headers as the logs', on the metrics path
shared_ptr<MetricsExporter> OtelState::BuildMetricsExporter(DatabaseInstance &db, const string &changed,
                                                            const Value &value) {
	auto config = ConfigAfter(db, changed, value);
	if (!HaveEndpoint(config, "OTEL_EXPORTER_OTLP_METRICS_ENDPOINT")) {
		return make_shared_ptr<NoMetricsExporter>("acl_otel_endpoint is empty");
	}
	return MakeOtlpMetricsExporter(config);
}

//! spec 008: the same endpoint, protocol, TLS and headers as the logs', on the span path
shared_ptr<Exporter> OtelState::BuildTraceExporter(DatabaseInstance &db, const string &changed, const Value &value) {
	auto config = ConfigAfter(db, changed, value);
	if (!HaveEndpoint(config, "OTEL_EXPORTER_OTLP_TRACES_ENDPOINT")) {
		return make_shared_ptr<NoneExporter>();
	}
	return make_shared_ptr<OtlpTraceExporter>(config);
}

//! spec 011: tresor's transports, from the same settings as the base's records and spans
shared_ptr<TresorExporter> OtelState::BuildTresorExporter(DatabaseInstance &db, const string &changed,
                                                          const Value &value) {
	auto config = ConfigAfter(db, changed, value);
	if (!HaveEndpoint(config, "OTEL_EXPORTER_OTLP_LOGS_ENDPOINT")) {
		return make_shared_ptr<NoneExporterOf<tresor::TresorAuditEvent>>();
	}
	return make_shared_ptr<OtlpTresorExporter>(config);
}

shared_ptr<TresorExporter> OtelState::BuildTresorTraceExporter(DatabaseInstance &db, const string &changed,
                                                               const Value &value) {
	auto config = ConfigAfter(db, changed, value);
	if (!HaveEndpoint(config, "OTEL_EXPORTER_OTLP_TRACES_ENDPOINT")) {
		return make_shared_ptr<NoneExporterOf<tresor::TresorAuditEvent>>();
	}
	return make_shared_ptr<OtlpTresorTraceExporter>(config);
}

void OtelState::Reconfigure(DatabaseInstance &db, const string &changed, const Value &value) {
	shared_ptr<OtelSink> current;
	{
		std::lock_guard<std::mutex> guard(lock);
		current = sink;
	}
	vector<string> names;
	auto exporter = BuildExporter(db, changed, value, names); // may throw: the SET is then refused
	shared_ptr<OtelMetrics> metrics_now;
	{
		std::lock_guard<std::mutex> guard(lock);
		header_names = std::move(names);
		metrics_now = metrics;
	}
	if (metrics_now) {
		metrics_now->SetExporter(BuildMetricsExporter(db, changed, value));
	}
	if (current) {
		// spec 008: the span lane rides the same settings
		auto lane = current->Traces();
		if (lane) {
			lane->SetExporter(BuildTraceExporter(db, changed, value));
		}
		current->SetExporter(std::move(exporter));
	}
	auto tresor_now = TresorSink();
	if (tresor_now) {
		// spec 011: tresor's lanes ride the same transport settings
		tresor_now->Records().SetExporter(BuildTresorExporter(db, changed, value));
		auto lane = tresor_now->Spans();
		if (lane) {
			lane->SetExporter(BuildTresorTraceExporter(db, changed, value));
		}
	}
}

vector<string> OtelState::HeaderNames() {
	std::lock_guard<std::mutex> guard(lock);
	return header_names;
}

string OtelState::StatusJson(DatabaseInstance &db) {
	shared_ptr<OtelSink> current;
	shared_ptr<OtelPolicy> rules;
	bool is_attached;
	{
		std::lock_guard<std::mutex> guard(lock);
		current = sink;
		rules = policy;
		is_attached = attached;
	}
	string json = "{\"attached\":" + string(is_attached ? "true" : "false");
	auto refused = AttachError();
	json += ",\"attach_error\":" + (refused.empty() ? string("null") : JsonQuote(refused));
	json += ",\"acl_loaded\":" +
	        string(db.GetObjectCache().Get<acl::AuditHooks>(acl::AuditHooks::ObjectType()) ? "true" : "false");
	json += ",\"endpoint\":" + JsonQuote(MaskUserinfo(SettingString(db, "acl_otel_endpoint", "")));
	json += ",\"exporter\":" + JsonQuote(current ? current->ExporterName() : "none (stopped)");
	json += ",\"headers\":[";
	auto names = HeaderNames();
	for (idx_t i = 0; i < names.size(); i++) {
		json += (i ? "," : "") + JsonQuote(names[i]);
	}
	json += "]";
	json += ",\"rules\":" + std::to_string(rules ? rules->RuleCount() : 0);
	shared_ptr<OtelMetrics> metrics_now;
	{
		std::lock_guard<std::mutex> guard(lock);
		metrics_now = metrics;
	}
	json += ",\"metrics\":" + (metrics_now ? metrics_now->StatusJson() : string("null"));
	// spec 006: what an orchestrator reads, and why it reads what it reads
	Value strict;
	bool is_strict = db.TryGetCurrentSetting("acl_otel_strict", strict) && !strict.IsNull() && strict.GetValue<bool>();
	json += ",\"strict\":" + string(is_strict ? "true" : "false");
	json += ",\"healthy\":" + string(Healthy(db) ? "true" : "false");
	int64_t since = 0;
	{
		std::lock_guard<std::mutex> guard(lock);
		since = health.LosingSince();
	}
	json += ",\"losing_since_us\":" + (since > 0 ? std::to_string(since) : string("null"));
	// spec 007: where the rules came from, and whether the last read of the table worked
	json += ",\"rules_source\":" + JsonQuote(RulesSource(db));
	json += ",\"rules_table\":" + JsonQuote(SettingString(db, "acl_otel_rules_table", ""));
	{
		std::lock_guard<std::mutex> guard(lock);
		json += ",\"rules_read_us\":" + (rules_read_us > 0 ? std::to_string(rules_read_us) : string("null"));
		json += ",\"rules_error\":" + (rules_error.empty() ? string("null") : JsonQuote(rules_error));
	}
	json += ",\"held_bytes\":" + std::to_string(HeldBytes());
	if (current) {
		auto &stats = current->stats;
		json += ",\"queue_fill\":" + std::to_string(current->QueueFill());
		json += ",\"queue_size\":" + std::to_string(current->QueueSize());
		json += ",\"received\":" + std::to_string(stats.received.load());
		json += ",\"exported\":" + std::to_string(stats.exported.load());
		json += ",\"batches\":" + std::to_string(stats.batches.load());
		json += ",\"batches_failed\":" + std::to_string(stats.exported_batches_failed.load());
		json += ",\"dropped\":{\"queue\":" + std::to_string(stats.dropped_queue.load()) +
		        ",\"no_exporter\":" + std::to_string(stats.dropped_no_exporter.load()) + "}";
		json += ",\"export_errors\":" + std::to_string(stats.export_errors.load());
		json += ",\"sampled\":" + std::to_string(stats.sampled.load());
		auto last = stats.last_export_us.load();
		json += ",\"last_export_us\":" + (last > 0 ? std::to_string(last) : string("null"));
		auto last_error = current->LastError();
		json += ",\"last_error\":" + (last_error.empty() ? string("null") : JsonQuote(last_error));
	}
	// spec 009: the profile's two settings in force, and how many profile events the sink was
	// handed (`events`, not `received`: the lanes' own `received` counts are matched by name)
	json += ",\"profile\":{\"plan\":" + string(SettingBool(db, "acl_otel_profile_plan", true) ? "true" : "false") +
	        ",\"spans\":" + string(SettingBool(db, "acl_otel_profile_spans", false) ? "true" : "false") +
	        ",\"events\":" + std::to_string(current ? current->profiles_received.load() : 0) + "}";
	// spec 008: the span lane, last - null while traces are off (nothing is allocated then)
	auto lane = current ? current->Traces() : nullptr;
	if (lane) {
		auto &spans = lane->stats;
		json += ",\"traces\":{\"mode\":" + JsonQuote(TraceModeName(current->TracesMode()));
		json += ",\"session_spans\":" + string(current->SessionSpans() ? "true" : "false");
		json += ",\"exporter\":" + JsonQuote(lane->ExporterName());
		json += ",\"queue_fill\":" + std::to_string(lane->QueueFill());
		json += ",\"queue_size\":" + std::to_string(lane->QueueSize());
		json += ",\"received\":" + std::to_string(spans.received.load());
		json += ",\"exported\":" + std::to_string(spans.exported.load());
		json += ",\"batches\":" + std::to_string(spans.batches.load());
		json += ",\"batches_failed\":" + std::to_string(spans.exported_batches_failed.load());
		json += ",\"dropped\":{\"queue\":" + std::to_string(spans.dropped_queue.load()) +
		        ",\"no_exporter\":" + std::to_string(spans.dropped_no_exporter.load()) +
		        ",\"unsampled\":" + std::to_string(spans.unsampled.load()) + "}";
		json += ",\"export_errors\":" + std::to_string(spans.export_errors.load());
		auto last = spans.last_export_us.load();
		json += ",\"last_export_us\":" + (last > 0 ? std::to_string(last) : string("null"));
		auto last_error = lane->LastError();
		json += ",\"last_error\":" + (last_error.empty() ? string("null") : JsonQuote(last_error)) + "}";
	} else {
		json += ",\"traces\":null";
	}
	// spec 018: the lineage lane - null while off; names of its own (`sent`, `lost_*`), as tresor's
	auto lineage_lane = current ? current->Lineage() : nullptr;
	shared_ptr<OpenLineageExporter> lineage_now;
	string lineage_to;
	string lineage_refused;
	{
		std::lock_guard<std::mutex> guard(lock);
		lineage_now = lineage_exporter;
		lineage_to = lineage_url;
		lineage_refused = lineage_error;
	}
	if (lineage_lane && lineage_now) {
		auto &delivery = *lineage_now->stats;
		auto &queued = lineage_lane->stats;
		auto bootstrap = BootstrapText();
		auto error = lineage_now->LastError();
		json += ",\"lineage\":{\"url\":" + JsonQuote(MaskUserinfo(lineage_to));
		json += ",\"key\":" + JsonQuote(lineage_now->KeySource());
		json += ",\"events\":" + std::to_string(queued.received.load());
		json += ",\"queue_fill\":" + std::to_string(lineage_lane->QueueFill());
		json += ",\"sent\":" + std::to_string(delivery.sent.load());
		json += ",\"rejected\":" + std::to_string(delivery.rejected.load());
		json += ",\"retried\":" + std::to_string(delivery.retried.load());
		json += ",\"lost_queue\":" + std::to_string(queued.dropped_queue.load());
		json += ",\"lost_retries\":" + std::to_string(delivery.lost_retries.load());
		json += ",\"lost_key\":" + std::to_string(delivery.lost_key.load());
		json += ",\"lost_stopped\":" + std::to_string(delivery.lost_stopped.load());
		json += ",\"parent_dropped\":" + std::to_string(delivery.parent_dropped.load());
		json += ",\"bootstrap\":" + (bootstrap.empty() ? string("null") : JsonQuote(bootstrap));
		json += ",\"last_error\":" + (error.empty() ? string("null") : JsonQuote(error)) + "}";
	} else if (!lineage_refused.empty()) {
		json += ",\"lineage\":{\"error\":" + JsonQuote(lineage_refused) + "}";
	} else {
		json += ",\"lineage\":null";
	}
	// spec 011: tresor's audit - attached or why not, and its lanes' numbers
	auto tresor_now = TresorSink();
	auto tresor_refused = TresorError();
	json += ",\"tresor\":{\"enabled\":" + string(SettingBool(db, "acl_otel_tresor", true) ? "true" : "false");
	json += ",\"attached\":" + string(tresor_now ? "true" : "false");
	json += ",\"error\":" + (tresor_refused.empty() ? string("null") : JsonQuote(tresor_refused));
	if (tresor_now) {
		// names of their own (`sent`, `lost_*`): the status is matched by name, and the records' and
		// spans' fields above must stay the only `exported` / `export_errors` / `received` in it
		auto &records = tresor_now->Records().stats;
		json += ",\"events\":" + std::to_string(tresor_now->received.load());
		json += ",\"records\":{\"sent\":" + std::to_string(records.exported.load()) +
		        ",\"lost_queue\":" + std::to_string(records.dropped_queue.load()) +
		        ",\"lost_no_exporter\":" + std::to_string(records.dropped_no_exporter.load()) +
		        ",\"lost_failed\":" + std::to_string(records.export_errors.load()) + "}";
		auto lane = tresor_now->Spans();
		json += ",\"spans\":" + string(lane ? "{\"sent\":" + std::to_string(lane->stats.exported.load()) +
		                                          ",\"unsampled\":" + std::to_string(lane->stats.unsampled.load()) + "}"
		                                    : "null");
	}
	json += "}";
	json += "}";
	return json;
}

} // namespace acl_otel
} // namespace duckdb
