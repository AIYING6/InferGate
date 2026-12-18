#include "infergate/scheduler/scheduler_core.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <random>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace infergate::scheduler {
namespace {

using nebula::base::Status;
using nebula::base::StatusCode;

std::string generateSchedulerInstanceId() {
    // A process-incarnation nonce is sufficient here: lease state is in-memory
    // and the nonce only has to prevent stale messages from aliasing a lease
    // created by a later scheduler process. Four random_device draws provide a
    // 128-bit namespace without introducing a persistent coordination service.
    std::random_device random;
    std::ostringstream stream;
    stream << std::hex << std::setfill('0');
    for (int i = 0; i < 4; ++i) {
        stream << std::setw(8) << static_cast<std::uint32_t>(random());
    }
    return stream.str();
}

// Error types whose completion is neutral for backend health but does not
// prove the engine finished prefill, so the request's prefix chain must not
// be learned:
//   - client_cancelled / slow_client / request_terminated: the gateway ended
//     the request on the client's behalf. request_terminated fires before
//     dispatch, so the chain describes KV that never existed.
//   - backend_rejected: a request-side 4xx. The request was dispatched, but
//     validation errors (bad parameters, context length exceeded) return
//     before prefill, so no KV was written either. Dispatched is not prefilled.
// All four are reported with success=true by the proxy (see
// ProxyServer::reportSchedulerCompletion and backendRejectionCountsAsFailure)
// so bursts of impatient clients or bad prompts cannot trip the circuit
// breaker. That is the health side; this is the learning side. Keep the two
// sets in step.
bool completionProvesPrefill(const CompletionReport& report) {
    return report.error_type != "client_cancelled" &&
           report.error_type != "slow_client" &&
           report.error_type != "request_terminated" &&
           report.error_type != "backend_rejected";
}

}  // namespace

// ---------------------------------------------------------------------------
// InMemoryLeaseStore
// ---------------------------------------------------------------------------

InMemoryLeaseStore::InMemoryLeaseStore(std::chrono::milliseconds default_ttl)
    : default_ttl_(default_ttl) {}

bool InMemoryLeaseStore::expiredLocked(const Entry& entry) const {
    return entry.steady_deadline <= std::chrono::steady_clock::now();
}

nebula::base::Result<std::size_t> InMemoryLeaseStore::put(
    const std::string& lease_id, LeaseRecord record) {
    std::lock_guard lock(mutex_);
    Entry& entry = entries_[lease_id];
    entry.record = std::move(record);
    // Translate the wall-clock expiry into a monotonic deadline. If the caller
    // did not set one (zero), fall back to the default TTL from construction.
    std::chrono::steady_clock::time_point deadline;
    if (entry.record.expires_at > std::chrono::system_clock::time_point{}) {
        const auto remaining = entry.record.expires_at - std::chrono::system_clock::now();
        deadline = std::chrono::steady_clock::now() +
                   std::max(remaining, std::chrono::system_clock::duration::zero());
    } else {
        deadline = std::chrono::steady_clock::now() + default_ttl_;
    }
    entry.steady_deadline = deadline;

    std::size_t count = 0U;
    for (const auto& [id, other] : entries_) {
        (void)id;
        if (other.record.backend_id == entry.record.backend_id &&
            !expiredLocked(other)) {
            ++count;
        }
    }
    return count;
}

nebula::base::Status InMemoryLeaseStore::renew(std::string_view lease_id,
                                                std::chrono::milliseconds ttl) {
    std::lock_guard lock(mutex_);
    const auto iterator = entries_.find(std::string(lease_id));
    if (iterator == entries_.end() || expiredLocked(iterator->second)) {
        return {StatusCode::kNotFound,
                "Lease does not exist or has expired: " + std::string(lease_id)};
    }
    iterator->second.steady_deadline = std::chrono::steady_clock::now() + ttl;
    iterator->second.record.expires_at = std::chrono::system_clock::now() + ttl;
    return Status::okStatus();
}

nebula::base::Result<LeaseRecord> InMemoryLeaseStore::remove(std::string_view lease_id) {
    std::lock_guard lock(mutex_);
    const auto iterator = entries_.find(std::string(lease_id));
    if (iterator == entries_.end()) {
        return Status(StatusCode::kNotFound,
                      "Lease does not exist or has expired: " + std::string(lease_id));
    }
    LeaseRecord record = std::move(iterator->second.record);
    entries_.erase(iterator);
    return record;
}

std::vector<LeaseRecord> InMemoryLeaseStore::reapExpired() {
    std::vector<LeaseRecord> expired;
    std::lock_guard lock(mutex_);
    for (auto iterator = entries_.begin(); iterator != entries_.end();) {
        if (!expiredLocked(iterator->second)) {
            ++iterator;
            continue;
        }
        expired.push_back(std::move(iterator->second.record));
        iterator = entries_.erase(iterator);
    }
    return expired;
}

std::size_t InMemoryLeaseStore::size() const {
    std::lock_guard lock(mutex_);
    return entries_.size();
}

nebula::base::Result<std::unordered_map<std::string, std::size_t>>
InMemoryLeaseStore::restore() {
    // Nothing is persisted; a fresh process starts with an empty lease table.
    return std::unordered_map<std::string, std::size_t>{};
}

// ---------------------------------------------------------------------------
// SchedulerCore
// ---------------------------------------------------------------------------

SchedulerCore::SchedulerCore(std::chrono::milliseconds lease_ttl,
                             std::string scheduler_instance_id,
                             std::shared_ptr<LeaseStore> lease_store)
    : lease_ttl_(lease_ttl),
      scheduler_instance_id_(scheduler_instance_id.empty()
                                 ? generateSchedulerInstanceId()
                                 : std::move(scheduler_instance_id)),
      lease_store_(lease_store ? std::move(lease_store)
                               : std::make_shared<InMemoryLeaseStore>(lease_ttl)) {
    if (lease_ttl_ <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("Lease TTL must be positive");
    }
}

Status SchedulerCore::restoreLeases() {
    auto restored = lease_store_->restore();
    if (!restored.ok()) {
        return restored.status();
    }
    for (const auto& [backend_id, count] : restored.value()) {
        (void)registry_.restoreActiveLeases(backend_id, count);
    }
    return Status::okStatus();
}

Status SchedulerCore::replaceBackends(std::vector<BackendInfo> backends) {
    return registry_.replaceBackends(std::move(backends));
}

nebula::base::Result<PickResult> SchedulerCore::pickEndpoint(
    const PickRequest& request) {
    if (request.model.empty() || request.request_id.empty()) {
        return Status(StatusCode::kInvalidArgument,
                      "PickEndpoint model and request_id must not be empty");
    }
    (void)reapExpiredLeases();
    auto reserved = registry_.reserveBest(request);
    if (!reserved.ok()) {
        return reserved.status();
    }

    const std::string lease_id = nextLeaseId();
    LeaseRecord record{reserved.value().backend.backend_id, request.model,
                       request.request_id,
                       std::chrono::system_clock::now() + lease_ttl_};
    {
        auto stored = lease_store_->put(lease_id, std::move(record));
        if (!stored.ok()) {
            // The registry already incremented active_leases; undo it so a
            // storage outage does not leak a phantom reservation.
            (void)registry_.releaseExpiredReservation(
                reserved.value().backend.backend_id, request.request_id);
            return stored.status();
        }
    }

    PickResult result;
    result.backend_id = reserved.value().backend.backend_id;
    result.host = reserved.value().backend.host;
    result.port = reserved.value().backend.port;
    result.endpoint = reserved.value().backend.endpoint();
    result.lease_id = lease_id;
    result.lease_ttl = lease_ttl_;
    result.policy_version = reserved.value().snapshot_version;
    result.degraded = reserved.value().backend.health == HealthState::kDegraded ||
                      reserved.value().backend.circuit == CircuitState::kHalfOpen;
    // Learned (block-LRU) affinity is the primary signal; the legacy static
    // cached_prefixes set can only raise it to a full hit, never lower it.
    const double legacy_affinity =
        (!request.prefix_cache_key.empty() &&
         reserved.value().backend.hasCachedPrefix(request.prefix_cache_key))
            ? 1.0
            : 0.0;
    result.prefix_affinity = std::max(reserved.value().prefix_affinity, legacy_affinity);
    result.prefix_cache_affinity = result.prefix_affinity > 0.0;
    if (reserved.value().backend.kv_cache_capacity_tokens > 0U) {
        const std::size_t requested = effectiveKvDemandTokens(
            reserved.value().backend, request, result.prefix_affinity);
        result.token_pressure =
            static_cast<double>(reserved.value().backend.kv_cache_used_tokens + requested) /
            static_cast<double>(reserved.value().backend.kv_cache_capacity_tokens);
    }
    return result;
}

Status SchedulerCore::renewLease(std::string_view lease_id) {
    if (lease_id.empty()) {
        return {StatusCode::kInvalidArgument, "lease_id must not be empty"};
    }
    return lease_store_->renew(lease_id, lease_ttl_);
}

Status SchedulerCore::completeLease(const CompletionReport& report) {
    if (report.lease_id.empty()) {
        return {StatusCode::kInvalidArgument, "lease_id must not be empty"};
    }

    auto removed = lease_store_->remove(report.lease_id);
    if (!removed.ok()) {
        return removed.status();
    }
    const LeaseRecord record = std::move(removed.value());
    return registry_.completeReservation(
        record.backend_id, record.request_id, report.success, report.ttft_ms,
        report.success && completionProvesPrefill(report));
}

std::size_t SchedulerCore::reapExpiredLeases() {
    auto expired = lease_store_->reapExpired();
    for (const auto& record : expired) {
        // Expired before completion: the request may still be running on the
        // backend, but its KV state is unknown to us. Drop the pending prefix
        // chain without learning it.
        (void)registry_.releaseExpiredReservation(record.backend_id, record.request_id);
    }
    return expired.size();
}

nebula::base::Status SchedulerCore::reportTelemetry(
    const BackendTelemetryReport& report) {
    if (report.backend_id.empty()) {
        return {StatusCode::kInvalidArgument, "backend_id must not be empty"};
    }
    return registry_.updateTelemetry(report);
}

nebula::base::Result<PrefixBlocksResult> SchedulerCore::forgetPrefixBlocks(
    std::string_view backend_id, const std::vector<std::uint64_t>& blocks) {
    if (backend_id.empty()) {
        return Status(StatusCode::kInvalidArgument, "backend_id must not be empty");
    }
    if (blocks.empty()) {
        return Status(StatusCode::kInvalidArgument, "blocks must not be empty");
    }
    return registry_.forgetPrefixBlocks(backend_id, blocks);
}

nebula::base::Result<PrefixBlocksResult> SchedulerCore::rememberPrefixBlocks(
    std::string_view backend_id, const std::vector<std::uint64_t>& blocks) {
    if (backend_id.empty()) {
        return Status(StatusCode::kInvalidArgument, "backend_id must not be empty");
    }
    if (blocks.empty()) {
        return Status(StatusCode::kInvalidArgument, "blocks must not be empty");
    }
    return registry_.rememberPrefixBlocks(backend_id, blocks);
}

nebula::base::Result<PrefixBlocksResult> SchedulerCore::clearPrefixBlocks(
    std::string_view backend_id) {
    if (backend_id.empty()) {
        return Status(StatusCode::kInvalidArgument, "backend_id must not be empty");
    }
    return registry_.clearPrefixBlocks(backend_id);
}

std::shared_ptr<const BackendSnapshot> SchedulerCore::snapshot() const {
    return registry_.snapshot();
}

std::size_t SchedulerCore::activeLeaseCount() const {
    return lease_store_->size();
}

std::string SchedulerCore::nextLeaseId() {
    const auto sequence = next_lease_id_.fetch_add(1U);
    return "lease_" + scheduler_instance_id_ + "_" + std::to_string(sequence);
}

}  // namespace infergate::scheduler
