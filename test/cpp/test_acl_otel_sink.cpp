// The sink (spec 001, R1.5 / R6.2 / R7 / R10.1), on its own: OnEvent returns at once whatever the
// exporter does, batches reach the exporter in order and in the configured size, a full queue drops
// and counts, an exporter that fails is counted as export errors, none configured as "no exporter",
// Flush drains what is queued and never waits on a stuck transport longer than its bound, and Stop
// joins the worker. Spec 008's lane: fed after the sampler, only with what a span can be built from,
// counted apart, gone when traces are off. Build + run via `GEN=ninja make test-cpp`.

#include "acl_otel.hpp"
#include "acl_otel_bytes.hpp"
#include "acl_otel_test_util.hpp"
#include "duckdb/storage/buffer_manager.hpp"

#include <chrono>
#include <thread>

using namespace duckdb;
using namespace acl_otel_test;

namespace {

struct Recording : acl_otel::Exporter {
	std::mutex lock;
	std::vector<std::vector<int64_t>> batches; // the seqs of each batch
	bool fail = false;
	int64_t stall_ms = 0;
	bool Export(const vector<acl::AuditEvent> &batch, string &error) override {
		if (stall_ms > 0) {
			std::this_thread::sleep_for(std::chrono::milliseconds(stall_ms));
		}
		std::lock_guard<std::mutex> guard(lock);
		std::vector<int64_t> seqs;
		for (auto &event : batch) {
			seqs.push_back(event.seq);
		}
		batches.push_back(std::move(seqs));
		if (fail) {
			error = "the collector said no";
			return false;
		}
		return true;
	}
	string Describe() const override {
		return "recording";
	}
	idx_t Count() {
		std::lock_guard<std::mutex> guard(lock);
		idx_t n = 0;
		for (auto &b : batches) {
			n += b.size();
		}
		return n;
	}
};

acl::AuditEvent MakeEvent(int64_t seq) {
	acl::AuditEvent event;
	event.seq = seq;
	event.kind = "statement";
	event.allowed = seq % 3 != 0;
	return event;
}

template <class F>
bool Within(int64_t ms, F done) {
	auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
	while (std::chrono::steady_clock::now() < until) {
		if (done()) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return done();
}

} // namespace

int main() {
	std::printf("test_acl_otel_sink\n");
	{
		auto recording = make_shared_ptr<Recording>();
		acl_otel::OtelSink sink(100, 4, 50, recording);
		for (int64_t i = 1; i <= 10; i++) {
			sink.OnEvent(MakeEvent(i));
		}
		Check(Within(2000, [&] { return recording->Count() == 10; }), "ten events exported");
		Check(sink.stats.received == 10 && sink.stats.exported == 10, "received and exported counted");
		std::lock_guard<std::mutex> guard(recording->lock);
		Check(recording->batches.size() >= 3 && recording->batches[0].size() == 4 && recording->batches[0][0] == 1 &&
		          recording->batches[0][3] == 4,
		      "batches of the configured size, in seq order");
	}
	{
		// a stuck exporter never holds OnEvent, and Flush is bounded
		auto recording = make_shared_ptr<Recording>();
		recording->stall_ms = 5000;
		acl_otel::OtelSink sink(8, 2, 20, recording);
		auto started = std::chrono::steady_clock::now();
		for (int64_t i = 1; i <= 20; i++) {
			sink.OnEvent(MakeEvent(i));
		}
		auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
		Check(spent.count() < 500,
		      "twenty OnEvent calls behind a stalled exporter took " + std::to_string(spent.count()) + "ms");
		Check(sink.stats.dropped_queue > 0,
		      "the full queue dropped and counted (" + std::to_string(sink.stats.dropped_queue.load()) + ")");
		started = std::chrono::steady_clock::now();
		sink.Flush();
		spent = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
		Check(spent.count() < 3000,
		      "Flush behind a stalled exporter returned in " + std::to_string(spent.count()) + "ms");
		sink.Stop();
	}
	{
		// a failing exporter: counted as export errors, with the last error kept
		auto recording = make_shared_ptr<Recording>();
		recording->fail = true;
		acl_otel::OtelSink sink(100, 1, 20, recording);
		sink.OnEvent(MakeEvent(1));
		Check(Within(2000, [&] { return sink.stats.export_errors == 1; }), "a refused batch is an export error");
		Check(sink.stats.exported == 0, "nothing counted as exported");
	}
	{
		// no exporter configured: dropped and said so, never an "error"
		acl_otel::OtelSink sink(100, 1, 20, nullptr);
		sink.OnEvent(MakeEvent(1));
		Check(Within(2000, [&] { return sink.stats.dropped_no_exporter == 1; }), "no exporter: dropped as such");
		Check(sink.stats.export_errors == 0, "...and not as an export error");
		Check(sink.ExporterName().rfind("none", 0) == 0, "the status names the stand-in");
		// swapping the transport in: the next batch goes there
		auto recording = make_shared_ptr<Recording>();
		sink.SetExporter(recording);
		sink.OnEvent(MakeEvent(2));
		Check(Within(2000, [&] { return recording->Count() == 1; }), "the swapped-in exporter receives the next event");
	}
	{
		// Stop: what is still queued is counted as dropped, OnEvent after Stop drops too
		auto recording = make_shared_ptr<Recording>();
		recording->stall_ms = 300;
		acl_otel::OtelSink sink(100, 50, 60000, recording);
		for (int64_t i = 1; i <= 10; i++) {
			sink.OnEvent(MakeEvent(i));
		}
		sink.Stop();
		sink.OnEvent(MakeEvent(11));
		Check(sink.stats.received == 11 && sink.stats.dropped_queue + sink.stats.exported == 11,
		      "after Stop every event is accounted for (exported or dropped)");
	}
	{
		// a batch configured larger than the queue: the queue would fill at 8 and never reach 512, so
		// OnEvent would stop waking the worker and everything would wait on the flush timer (a minute
		// here). The batch is clamped to the queue instead, so the events go out at once.
		auto recording = make_shared_ptr<Recording>();
		acl_otel::OtelSink sink(8, 512, 60000, recording);
		for (int64_t i = 1; i <= 8; i++) {
			sink.OnEvent(MakeEvent(i));
		}
		Check(Within(2000, [&] { return recording->Count() == 8; }),
		      "a batch bigger than the queue still leaves without waiting for the flush timer");
		Check(sink.stats.dropped_queue == 0, "...and nothing was dropped on the way");
	}
	{
		// spec 008: the span lane - fed with span candidates only, after the sampler, counted apart
		auto recording = make_shared_ptr<Recording>();
		auto lane_recording = make_shared_ptr<Recording>();
		acl_otel::OtelSink sink(100, 1, 20, recording);
		Check(!sink.Traces() && sink.TracesMode() == acl_otel::TraceMode::OFF, "no lane until traces are on");
		auto lane = make_shared_ptr<acl_otel::EventQueue>(100, 1, 20, lane_recording);
		sink.SetTraces(lane, acl_otel::TraceMode::LINKED, false);
		auto traced = MakeEvent(1);
		traced.rewrite_us = 100;
		traced.traceparent = "00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01";
		auto orphan = MakeEvent(2);
		orphan.rewrite_us = 100;
		auto unsampled = MakeEvent(4);
		unsampled.rewrite_us = 100;
		unsampled.traceparent = "00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-00";
		auto unmeasured = MakeEvent(5); // rewrite_us stays -1
		unmeasured.traceparent = traced.traceparent;
		sink.OnEvent(traced);
		sink.OnEvent(orphan);
		sink.OnEvent(unsampled);
		sink.OnEvent(unmeasured);
		Check(Within(2000, [&] { return recording->Count() == 4; }), "every record went out on its own lane");
		Check(Within(2000, [&] { return lane_recording->Count() == 1; }), "linked: one span, the traced decision");
		Check(Within(2000, [&] { return lane->stats.exported == 1; }) && lane->stats.received == 2 &&
		          lane->stats.unsampled == 1,
		      "the lane counts what it was handed, and the caller's 00 apart");
		{
			std::lock_guard<std::mutex> guard(lane_recording->lock);
			Check(lane_recording->batches[0][0] == 1, "...and it is the traced one");
		}
		sink.SetTraces(lane, acl_otel::TraceMode::ALL, false);
		sink.OnEvent(orphan);
		Check(Within(2000, [&] { return lane_recording->Count() == 2; }), "all: the orphan is a span too");
		auto session = MakeEvent(7);
		session.kind = "session";
		session.duration_us = 5;
		sink.OnEvent(session);
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		Check(lane_recording->Count() == 2, "a session close is not a span until its switch is on");
		sink.SetTraces(lane, acl_otel::TraceMode::ALL, true);
		sink.OnEvent(session);
		Check(Within(2000, [&] { return lane_recording->Count() == 3; }), "...and is one with it");
		// spec 005: a record and its span are sampled together
		sink.SetSampler(make_shared_ptr<acl_otel::Sampler>("0"));
		sink.OnEvent(traced);
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		Check(lane_recording->Count() == 3 && sink.stats.sampled == 1, "a sampled-away decision is no span either");
		sink.SetSampler(nullptr);
		// off: the lane is detached, and what arrives now is not a span
		sink.SetTraces(nullptr, acl_otel::TraceMode::OFF, false);
		Check(!sink.Traces(), "off: no lane");
		sink.OnEvent(traced);
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		Check(lane_recording->Count() == 3, "...and nothing more arrives");
		lane->Stop();
	}
	{
		// Flush drains both lanes, each within its own bound, so a stalled trace backend never holds
		// the base's audit thread longer than the records' bound plus the spans'
		auto recording = make_shared_ptr<Recording>();
		auto stalled = make_shared_ptr<Recording>();
		stalled->stall_ms = 5000;
		acl_otel::OtelSink sink(100, 1, 20, recording);
		auto lane = make_shared_ptr<acl_otel::EventQueue>(100, 1, 20, stalled);
		sink.SetTraces(lane, acl_otel::TraceMode::ALL, false);
		auto traced = MakeEvent(1);
		traced.rewrite_us = 10;
		sink.OnEvent(traced);
		auto started = std::chrono::steady_clock::now();
		sink.Flush();
		auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
		Check(spent.count() < 4500,
		      "Flush behind a stalled span lane returned in " + std::to_string(spent.count()) + "ms");
		Check(sink.FlushNow(), "the records' own flush answers true: their lane is idle");
		sink.Stop();
		Check(sink.stats.received == 1 && lane->stats.received == 1, "one decision, on both lanes");
	}
	{
		// spec 035: a lane is bounded in bytes too, and duckdb's pool counts what it holds - while queued and while
		// a slow transport still has the batch
		DuckDB db(nullptr);
		auto &buffers = BufferManager::GetBufferManager(*db.instance);
		auto pool = DBConfig::GetConfig(*db.instance).buffer_pool;
		auto before = buffers.GetUsedMemory();
		auto recording = make_shared_ptr<Recording>();
		recording->stall_ms = 300;
		auto large = MakeEvent(1);
		large.reason = string(1 << 20, 'x');
		auto weight = acl_otel::EventBytes(large);
		Check(weight > (1 << 20) && weight < (1 << 20) + 4096, "an event weighs what it carries");
		acl_otel::OtelSink sink(1000, 2, 20, recording);
		sink.Records().Bound(4 * weight + 100, pool);
		for (int64_t i = 0; i < 10; i++) {
			sink.OnEvent(large);
		}
		Check(sink.stats.dropped_queue == 6, "four fit, though a thousand events would");
		Check(sink.Records().HeldBytes() == 4 * weight && buffers.GetUsedMemory() == before + 4 * weight,
		      "the pool counts them");
		Check(Within(1000, [&] { return sink.QueueFill() == 2; }) && sink.Records().HeldBytes() == 4 * weight,
		      "a batch on its way out is still held");
		Check(Within(3000, [&] { return sink.stats.exported == 4 && sink.Records().HeldBytes() == 0; }) &&
		          buffers.GetUsedMemory() == before,
		      "given back when it is delivered");
		sink.OnEvent(large);
		Check(sink.stats.dropped_queue == 6, "and there is room again");
		recording->stall_ms = 0;
		sink.Stop();
		Check(sink.Records().HeldBytes() == 0 && buffers.GetUsedMemory() == before, "nothing is held after a stop");
		// heavy events fill the bytes before a batch is full: half of them is worth a batch, or the rest would be
		// dropped with an idle transport
		acl_otel::OtelSink heavy(1000, 100, 60000, recording);
		heavy.Records().Bound(4 * weight, pool);
		heavy.OnEvent(large);
		heavy.OnEvent(large);
		Check(Within(2000, [&] { return heavy.stats.exported == 2; }), "half of the bytes wakes the worker");
		heavy.Stop();
		// 0: the count of events alone
		acl_otel::OtelSink unbounded(1000, 100, 60000, recording);
		unbounded.Records().Bound(0, pool);
		for (int64_t i = 0; i < 20; i++) {
			unbounded.OnEvent(large);
		}
		Check(unbounded.stats.dropped_queue == 0 && buffers.GetUsedMemory() == before + 20 * weight,
		      "0 bounds nothing, and is counted");
		unbounded.Stop();
		Check(buffers.GetUsedMemory() == before, "what a stop loses is given back");
	}
	{
		// a lineage payload is weighed with what it names
		acl_otel::LineageEvent event;
		auto empty = acl_otel::EventBytes(event);
		auto lineage = make_shared_ptr<acl::AuditLineage>();
		event.lineage = lineage;
		auto bare = acl_otel::EventBytes(event);
		acl::AuditLineageEdge edge;
		edge.target_field = string(100, 'f');
		edge.functions.push_back({string(50, 'g'), "emeans"});
		lineage->edges.assign(1000, edge);
		Check(empty < bare && acl_otel::EventBytes(event) >= bare + 1000 * (sizeof(edge) + 156), "every edge counts");
		tresor::TresorAuditEvent secret;
		auto light = acl_otel::EventBytes(secret);
		secret.reason = string(1000, 'r');
		Check(acl_otel::EventBytes(secret) == light + 1000, "tresor's too");
	}
	std::printf("PASS\n");
	return 0;
}
