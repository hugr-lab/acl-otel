//===----------------------------------------------------------------------===//
// acl_otel_bytes.hpp - what the queued events weigh (spec 035)
//===----------------------------------------------------------------------===//

#pragma once

#include "acl_otel.hpp"

namespace duckdb {
namespace acl_otel {

//! The bytes an event holds while it is queued, by the sizes of what it carries. A lineage payload is weighed whole,
//! though its events share it with the base's ring: here is what keeps it once the ring has let it go.
idx_t EventBytes(const acl::AuditEvent &event);
idx_t EventBytes(const tresor::TresorAuditEvent &event);
idx_t EventBytes(const LineageEvent &event);

} // namespace acl_otel
} // namespace duckdb
