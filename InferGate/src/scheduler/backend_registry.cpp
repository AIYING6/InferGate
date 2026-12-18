#include "infergate/scheduler/backend_registry.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <utility>

namespace infergate::scheduler {
namespace {

using nebula::base::Status;
using nebula::base::StatusCode;

// libstdc++'s unordered_map::erase has no transparent-key overload (only
// find/count do), so heterogeneous erasure is find + erase(iterator).
template <typename Map, typename Key>
void eraseTransparent(Map& map, const Key& key) {
    const auto iterator = map.find(key);
    if (iterator != map.end()) {
        map.erase(iterator);
    }
}

// 64 rendered bytes ≈ 16 tokens at the 4 bytes/token routing heuristic.
constexpr std::size_t kTokensPerPrefixBlock = 16U;
// Fallback when the backend does not report kv_cache_capacity_tokens. Sized so
// the LRU is meaningful (≈ 65k tokens of prompt history) but bounded.
constexpr std::size_t kDefaultPrefixLruBlocks = 4096U;

std::size_t prefixLruCapacity(const BackendInfo& backend) {
    if (backend.kv_cache_capacity_tokens == 0U) {
        return kDefaultPrefixLruBlocks;
    }
    const std::size_t blocks = backend.kv_cache_capacity_tokens / kTokensPerPrefixBlock;
    return blocks == 0U ? 1U : blocks;
}

}  // namespace

BackendRegistry::BackendRegistry()
    : snapshot_(std::make_shared<const BackendSnapshot>()) {}

Status BackendRegistry::validateBackend(const BackendInfo& backend) {
    if (backend.backend_id.empty()) {
        return {StatusCode::kInvalidArgument, "backend_id must not be empty"};
    }
    if (backend.host.empty()) {
        return {StatusCode::kInvalidArgument,
                "Backend " + backend.backend_id + " host must not be empty"};
    }
    if (backend.port == 0U) {
        return {StatusCode::kInvalidArgument,
                "Backend " + backend.backend_id + " port must be non-zero"};
    }
    if (backend.models.empty()) {
        return {StatusCode::kInvalidArgument,
                "Backend " + backend.backend_id + " must serve at least one model"};
    }
    if (backend.capacity == 0U) {
        return {StatusCode::kInvalidArgument,
                "Backend " + backend.backend_id + " capacity must be positive"};
    }
    if (backend.active_leases > backend.capacity) {
        return {StatusCode::kInvalidArgument,
                "Backend " + backend.backend_id + " active leases exceed capacity"};
    }
    if (!std::isfinite(backend.ewma_ttft_ms) || backend.ewma_ttft_ms < 0.0) {
        return {StatusCode::kInvalidArgument,
                "Backend " + backend.backend_id + " has invalid EWMA TTFT"};
    }
    if (!std::isfinite(backend.recent_error_rate) ||
        backend.recent_error_rate < 0.0 || backend.recent_error_rate > 1.0) {
        return {StatusCode::kInvalidArgument,
                "Backend " + backend.backend_id + " has invalid recent error rate"};
    }
    if (backend.capabilities.max_context_tokens == 0U ||
        backend.capabilities.max_output_tokens == 0U) {
        return {StatusCode::kInvalidArgument,
                "Backend " + backend.backend_id + " token limits must be positive"};
    }
    if (backend.capabilities.max_output_tokens >
        backend.capabilities.max_context_tokens) {
        return {StatusCode::kInvalidArgument,
                "Backend " + backend.backend_id +
                    " max_output_tokens exceeds max_context_tokens"};
    }
    if (backend.kv_cache_capacity_tokens > 0U &&
        backend.kv_cache_used_tokens > backend.kv_cache_capacity_tokens) {
        return {StatusCode::kInvalidArgument,
                "Backend " + backend.backend_id + " KV cache usage exceeds capacity"};
    }

    std::set<std::string, std::less<>> models;
    for (const auto& model : backend.models) {
        if (model.empty()) {
            return {StatusCode::kInvalidArgument,
                    "Backend " + backend.backend_id + " contains an empty model name"};
        }
        if (!models.insert(model).second) {
            return {StatusCode::kInvalidArgument,
                    "Backend " + backend.backend_id + " contains duplicate model " + model};
        }
    }
    return Status::okStatus();
}

Status BackendRegistry::replaceBackends(std::vector<BackendInfo> backends) {
    if (backends.empty()) {
        return {StatusCode::kInvalidArgument, "Backend list must not be empty"};
    }

    std::set<std::string, std::less<>> ids;
    for (const auto& backend : backends) {
        const Status status = validateBackend(backend);
        if (!status.ok()) {
            return status;
        }
        if (!ids.insert(backend.backend_id).second) {
            return {StatusCode::kInvalidArgument,
                    "Duplicate backend ID: " + backend.backend_id};
        }
    }

    std::lock_guard lock(mutex_);
    for (auto& replacement : backends) {
        const auto old_index = backend_index_.find(replacement.backend_id);
        if (old_index == backend_index_.end()) {
            continue;
        }
        const BackendInfo& current = backends_[old_index->second];
        replacement.active_leases = current.active_leases;
        replacement.queue_depth = current.queue_depth;
        replacement.ewma_ttft_ms = current.ewma_ttft_ms;
        replacement.recent_error_rate = current.recent_error_rate;
        replacement.kv_cache_used_tokens = current.kv_cache_used_tokens;
        // `cached_prefixes` is dual-sourced: a static config may declare
        // pre-warmed prefixes, while runtime CompletionReports overwrite the
        // set with whatever the backend currently holds. Preserve the live
        // set only when the replacement does not carry an explicit declaration;
        // otherwise an operator-provided warm list would be silently dropped.
        if (replacement.cached_prefixes.empty()) {
            replacement.cached_prefixes = current.cached_prefixes;
        }
    }

    backends_ = std::move(backends);
    rebuildIndexesLocked();

    // (Re)size each backend's prefix LRU from its declared KV capacity. Shrinking
    // evicts from the tail; growth keeps existing knowledge. Backends that were
    // removed from the list have their LRU dropped entirely.
    std::unordered_map<std::string, PrefixCacheLru, TransparentStringHash, std::equal_to<>>
        next_lrus;
    for (const auto& backend : backends_) {
        auto current = prefix_lrus_.find(backend.backend_id);
        if (current != prefix_lrus_.end()) {
            current->second.setCapacity(prefixLruCapacity(backend));
            next_lrus.emplace(backend.backend_id, std::move(current->second));
        } else {
            PrefixCacheLru fresh;
            fresh.setCapacity(prefixLruCapacity(backend));
            next_lrus.emplace(backend.backend_id, std::move(fresh));
        }
    }
    prefix_lrus_ = std::move(next_lrus);

    (void)markStateChangedLocked();
    return Status::okStatus();
}

nebula::base::Result<BackendReservation> BackendRegistry::reserveBest(
    const PickRequest& request) {
    if (request.model.empty()) {
        return Status(StatusCode::kInvalidArgument, "Scheduling model must not be empty");
    }

    std::lock_guard lock(mutex_);
    const auto candidates = model_index_.find(request.model);
    if (candidates == model_index_.end()) {
        return Status(StatusCode::kUnavailable,
                      "No schedulable backend serves model: " + request.model);
    }

    BackendInfo* selected = nullptr;
    double selected_score = 0.0;
    double selected_affinity = 0.0;
    for (const std::size_t index : candidates->second) {
        BackendInfo& backend = backends_[index];
        if (!backendEligibleForRequest(backend, request)) {
            continue;
        }
        double affinity = 0.0;
        if (!request.prefix_blocks.empty()) {
            const auto lru = prefix_lrus_.find(backend.backend_id);
            if (lru != prefix_lrus_.end()) {
                affinity = lru->second.affinity(request.prefix_blocks);
            }
        }
        const double candidate_score =
            backendSchedulingScore(backend, request, 0U, affinity);
        if (selected == nullptr || candidate_score < selected_score ||
            (candidate_score == selected_score &&
             backend.backend_id < selected->backend_id)) {
            selected = &backend;
            selected_score = candidate_score;
            selected_affinity = affinity;
        }
    }

    if (selected == nullptr) {
        return Status(StatusCode::kUnavailable,
                      "No backend satisfies model/context/capability constraints for: " +
                          request.model);
    }

    ++selected->active_leases;
    if (!request.prefix_blocks.empty()) {
        pending_prefix_blocks_[request.request_id] = request.prefix_blocks;
    }
    BackendReservation result;
    result.backend = *selected;
    result.snapshot_version = markStateChangedLocked();
    result.prefix_affinity = selected_affinity;
    return result;
}

nebula::base::Result<BackendInfo> BackendRegistry::reserveBest(
    std::string_view model) {
    PickRequest request;
    request.model = std::string(model);
    request.request_id = "registry-direct";
    auto reservation = reserveBest(request);
    if (!reservation.ok()) {
        return reservation.status();
    }
    return reservation.value().backend;
}

Status BackendRegistry::completeReservation(
    std::string_view backend_id, std::string_view request_id, bool success,
    std::optional<std::uint64_t> ttft_ms, bool learn_prefix) {
    std::lock_guard lock(mutex_);
    BackendInfo* backend = findBackendLocked(backend_id);
    if (backend == nullptr) {
        return {StatusCode::kNotFound,
                "Backend not found while completing lease: " + std::string(backend_id)};
    }
    if (backend->active_leases > 0U) {
        --backend->active_leases;
    }

    // Learn the prompt's block chain only when the engine is known to have
    // completed prefill: a failed request may have been rejected before
    // prefill, and a client-side termination may never have been dispatched
    // at all. Either way there may be no KV behind the chain.
    if (!request_id.empty()) {
        const auto pending = pending_prefix_blocks_.find(request_id);
        if (pending != pending_prefix_blocks_.end()) {
            if (learn_prefix) {
                const auto lru = prefix_lrus_.find(backend->backend_id);
                if (lru != prefix_lrus_.end()) {
                    lru->second.remember(pending->second);
                }
            }
            pending_prefix_blocks_.erase(pending);
        }
    }

    constexpr double kAlpha = 0.2;
    backend->recent_error_rate =
        (1.0 - kAlpha) * backend->recent_error_rate + kAlpha * (success ? 0.0 : 1.0);
    if (ttft_ms.has_value()) {
        backend->ewma_ttft_ms =
            (1.0 - kAlpha) * backend->ewma_ttft_ms +
            kAlpha * static_cast<double>(*ttft_ms);
    }
    (void)markStateChangedLocked();
    return Status::okStatus();
}

Status BackendRegistry::releaseExpiredReservation(std::string_view backend_id,
                                                  std::string_view request_id) {
    std::lock_guard lock(mutex_);
    if (!request_id.empty()) {
        // Expired before completion: KV state is unknown, so drop without learning.
        eraseTransparent(pending_prefix_blocks_, request_id);
    }
    BackendInfo* backend = findBackendLocked(backend_id);
    if (backend == nullptr) {
        return {StatusCode::kNotFound,
                "Backend not found while reaping expired lease: " +
                    std::string(backend_id)};
    }
    if (backend->active_leases > 0U) {
        --backend->active_leases;
    }
    (void)markStateChangedLocked();
    return Status::okStatus();
}

Status BackendRegistry::restoreActiveLeases(std::string_view backend_id,
                                            std::size_t count) {
    std::lock_guard lock(mutex_);
    BackendInfo* backend = findBackendLocked(backend_id);
    if (backend == nullptr) {
        return {StatusCode::kNotFound,
                "Cannot restore leases for unknown backend: " +
                    std::string(backend_id)};
    }
    backend->active_leases += count;
    (void)markStateChangedLocked();
    return Status::okStatus();
}

Status BackendRegistry::updateStates(std::string_view backend_id,
                                     LifecycleState lifecycle,
                                     HealthState health,
                                     CircuitState circuit) {
    std::lock_guard lock(mutex_);
    BackendInfo* backend = findBackendLocked(backend_id);
    if (backend == nullptr) {
        return {StatusCode::kNotFound,
                "Backend not found: " + std::string(backend_id)};
    }
    backend->lifecycle = lifecycle;
    backend->health = health;
    backend->circuit = circuit;
    (void)markStateChangedLocked();
    return Status::okStatus();
}

Status BackendRegistry::updateTelemetry(const BackendTelemetryReport& report) {
    std::lock_guard lock(mutex_);
    BackendInfo* backend = findBackendLocked(report.backend_id);
    if (backend == nullptr) {
        return {StatusCode::kNotFound, "Backend not found: " + report.backend_id};
    }
    if (report.kv_cache_used_tokens.has_value() &&
        backend->kv_cache_capacity_tokens > 0U &&
        *report.kv_cache_used_tokens > backend->kv_cache_capacity_tokens) {
        return {StatusCode::kInvalidArgument,
                "KV cache telemetry exceeds backend capacity"};
    }
    if (report.queue_depth.has_value()) {
        backend->queue_depth = *report.queue_depth;
    }
    if (report.kv_cache_used_tokens.has_value()) {
        backend->kv_cache_used_tokens = *report.kv_cache_used_tokens;
    }
    if (report.cached_prefixes.has_value()) {
        backend->cached_prefixes = *report.cached_prefixes;
    }
    (void)markStateChangedLocked();
    return Status::okStatus();
}

nebula::base::Result<PrefixBlocksResult> BackendRegistry::forgetPrefixBlocks(
    std::string_view backend_id, const std::vector<std::uint64_t>& blocks) {
    std::lock_guard lock(mutex_);
    BackendInfo* backend = findBackendLocked(backend_id);
    if (backend == nullptr) {
        return Status(StatusCode::kNotFound,
                      "Backend not found while forgetting prefix blocks: " +
                          std::string(backend_id));
    }
    PrefixBlocksResult result;
    result.backend_id = backend->backend_id;
    const auto lru = prefix_lrus_.find(backend->backend_id);
    if (lru == prefix_lrus_.end()) {
        return result;  // LRU disabled for this backend: nothing to forget.
    }
    for (const std::uint64_t block : blocks) {
        if (lru->second.forget(block)) {
            ++result.forgotten;
        }
    }
    result.remaining = lru->second.size();
    if (result.forgotten > 0U) {
        // The snapshot does not carry the LRU, but a corrected estimate changes
        // the next pick; bump the version so snapshot consumers (and the
        // access log's policy_version) can see that routing state moved.
        (void)markStateChangedLocked();
    }
    return result;
}

nebula::base::Result<PrefixBlocksResult> BackendRegistry::rememberPrefixBlocks(
    std::string_view backend_id, const std::vector<std::uint64_t>& blocks) {
    std::lock_guard lock(mutex_);
    BackendInfo* backend = findBackendLocked(backend_id);
    if (backend == nullptr) {
        return Status(StatusCode::kNotFound,
                      "Backend not found while remembering prefix blocks: " +
                          std::string(backend_id));
    }
    PrefixBlocksResult result;
    result.backend_id = backend->backend_id;
    const auto lru = prefix_lrus_.find(backend->backend_id);
    if (lru == prefix_lrus_.end()) {
        return result;  // LRU disabled for this backend: nothing to remember.
    }
    result.remembered = lru->second.rememberCounted(blocks);
    result.remaining = lru->second.size();
    if (result.remembered > 0U) {
        (void)markStateChangedLocked();
    }
    return result;
}

nebula::base::Result<PrefixBlocksResult> BackendRegistry::clearPrefixBlocks(
    std::string_view backend_id) {
    std::lock_guard lock(mutex_);
    BackendInfo* backend = findBackendLocked(backend_id);
    if (backend == nullptr) {
        return Status(StatusCode::kNotFound,
                      "Backend not found while clearing prefix blocks: " +
                          std::string(backend_id));
    }
    PrefixBlocksResult result;
    result.backend_id = backend->backend_id;
    const auto lru = prefix_lrus_.find(backend->backend_id);
    if (lru == prefix_lrus_.end()) {
        return result;  // LRU disabled for this backend: nothing to clear.
    }
    result.forgotten = lru->second.clear();
    result.remaining = 0U;
    if (result.forgotten > 0U) {
        (void)markStateChangedLocked();
    }
    return result;
}

std::shared_ptr<const BackendSnapshot> BackendRegistry::snapshot() const {
    const std::uint64_t requested_version = version_.load(std::memory_order_acquire);
    auto cached = snapshot_.load(std::memory_order_acquire);
    if (cached != nullptr && cached->version == requested_version) {
        return cached;
    }

    std::lock_guard lock(mutex_);
    const std::uint64_t current_version = version_.load(std::memory_order_relaxed);
    cached = snapshot_.load(std::memory_order_relaxed);
    if (cached != nullptr && cached->version == current_version) {
        return cached;
    }

    auto next = std::make_shared<BackendSnapshot>();
    next->version = current_version;
    next->backends = backends_;
    auto immutable = std::shared_ptr<const BackendSnapshot>(std::move(next));
    snapshot_.store(immutable, std::memory_order_release);
    return immutable;
}

BackendInfo* BackendRegistry::findBackendLocked(std::string_view backend_id) {
    const auto iterator = backend_index_.find(backend_id);
    if (iterator == backend_index_.end()) {
        return nullptr;
    }
    return &backends_[iterator->second];
}

void BackendRegistry::rebuildIndexesLocked() {
    backend_index_.clear();
    model_index_.clear();
    backend_index_.reserve(backends_.size());

    for (std::size_t index = 0; index < backends_.size(); ++index) {
        const BackendInfo& backend = backends_[index];
        backend_index_.emplace(backend.backend_id, index);
        for (const auto& model : backend.models) {
            model_index_[model].push_back(index);
        }
    }
}

std::uint64_t BackendRegistry::markStateChangedLocked() {
    return version_.fetch_add(1U, std::memory_order_release) + 1U;
}

}  // namespace infergate::scheduler
