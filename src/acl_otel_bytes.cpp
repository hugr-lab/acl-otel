// spec 035: the weight of a queued event - the count duckdb-acl's own queue makes of it (its spec 190)
#include "acl_otel_bytes.hpp"

namespace duckdb {
namespace acl_otel {

namespace {

idx_t FieldBytes(const acl::AuditLineageField &field) {
	idx_t bytes = sizeof(field) + field.name.size() + field.type.size();
	for (auto &child : field.fields) {
		bytes += FieldBytes(child);
	}
	return bytes;
}

idx_t TextBytes(const vector<string> &texts) {
	idx_t bytes = 0;
	for (auto &text : texts) {
		bytes += sizeof(string) + text.size();
	}
	return bytes;
}

} // namespace

idx_t EventBytes(const LineageEvent &event) {
	idx_t bytes = sizeof(event);
	if (!event.lineage) {
		return bytes;
	}
	auto &lineage = *event.lineage;
	bytes += sizeof(lineage) + lineage.event_type.size() + lineage.run_id.size() + lineage.job_ns.size() +
	         lineage.job_name.size() + lineage.sql.size() + lineage.dialect.size() + lineage.client.size() +
	         lineage.issuer.size() + lineage.subject.size() + lineage.node_group.size() + TextBytes(lineage.roles);
	for (auto *ref : {&lineage.parent, &lineage.root_parent}) {
		bytes += ref->ns.size() + ref->job.size() + ref->run_id.size();
	}
	bytes += (lineage.inputs.size() + lineage.outputs.size()) * sizeof(int32_t);
	for (auto &dataset : lineage.datasets) {
		bytes += sizeof(dataset) + dataset.ns.size() + dataset.name.size() + dataset.dataset_type.size() +
		         dataset.lifecycle.size();
		for (auto &field : dataset.schema) {
			bytes += FieldBytes(field);
		}
		for (auto &symlink : dataset.symlinks) {
			bytes += sizeof(symlink) + symlink.ns.size() + symlink.name.size() + symlink.type.size();
		}
		for (auto &tag : dataset.tags) {
			bytes += sizeof(tag) + tag.key.size() + tag.value.size() + tag.field.size();
		}
	}
	for (auto &edge : lineage.edges) {
		bytes +=
		    sizeof(edge) + edge.target_field.size() + edge.source_field.size() + edge.type.size() + edge.subtype.size();
		for (auto &function : edge.functions) {
			bytes += sizeof(function) + function.name.size() + function.extension.size();
		}
	}
	return bytes;
}

idx_t EventBytes(const acl::AuditEvent &event) {
	idx_t bytes = sizeof(event) + event.node.size() + event.door.size() + event.session.size() + event.kind.size() +
	              event.statement.size() + event.reason_code.size() + event.reason.size() +
	              event.correlation_id.size() + event.traceparent.size() + event.detail.size();
	auto &principal = event.principal;
	bytes += principal.subject.size() + principal.issuer.size() + principal.ingest_stream.size() +
	         principal.session.size() + TextBytes(principal.roles);
	for (auto &claim : principal.claims) {
		bytes += 2 * sizeof(string) + claim.first.size() + claim.second.size() + 32; // a node of the map
	}
	for (auto &object : event.objects) {
		bytes += sizeof(object) + object.name.size() + object.capability.size();
	}
	for (auto &source : event.sources) {
		bytes += sizeof(source) + source.source.size() + source.kind.size();
	}
	for (auto &node : event.plan) {
		bytes += sizeof(node) + node.type.size() + node.kind.size() + node.source.size();
	}
	return bytes;
}

idx_t EventBytes(const tresor::TresorAuditEvent &event) {
	idx_t bytes = sizeof(event);
	for (auto *text :
	     {&event.kind, &event.outcome, &event.reason_code, &event.reason, &event.service, &event.host, &event.login,
	      &event.principal, &event.user, &event.acl_session, &event.actor, &event.actor_session, &event.correlation_id,
	      &event.traceparent, &event.secret, &event.secret_type, &event.target, &event.detail}) {
		bytes += text->size();
	}
	return bytes;
}

} // namespace acl_otel
} // namespace duckdb
