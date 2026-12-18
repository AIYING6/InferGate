#include "infergate/scheduler/scheduler_types.h"

#include <string>

#include "nebula/base/status.h"

// Scheduling policy: enum naming, BackendInfo capability checks, and the
// eligibility / scoring functions the scheduler uses to pick a backend.
// Config loading lives in scheduler_config.cpp; IPC encoding in
// scheduler_wire.cpp.

namespace infergate::scheduler {

namespace {

using nebula::base::Result;
using nebula::base::Status;
using nebula::base::StatusCode;

Status invalid(std::string message) {
    return Status(StatusCode::kInvalidArgument, std::move(message));
}

}  // namespace

std::string_view lifecycleStateName(LifecycleState state) noexcept {
    switch (state) {
        case LifecycleState::kStarting: return "Starting";
        case LifecycleState::kWarming: return "Warming";
        case LifecycleState::kReady: return "Ready";
        case LifecycleState::kDraining: return "Draining";
        case LifecycleState::kOffline: return "Offline";
    }
    return "Unknown";
}

std::string_view healthStateName(HealthState state) noexcept {
    switch (state) {
        case HealthState::kHealthy: return "Healthy";
        case HealthState::kDegraded: return "Degraded";
        case HealthState::kUnhealthy: return "Unhealthy";
    }
    return "Unknown";
}

std::string_view circuitStateName(CircuitState state) noexcept {
    switch (state) {
        case CircuitState::kClosed: return "Closed";
        case CircuitState::kOpen: return "Open";
        case CircuitState::kHalfOpen: return "HalfOpen";
    }
    return "Unknown";
}

Result<LifecycleState> parseLifecycleState(std::string_view text) {
    if (text == "Starting") return LifecycleState::kStarting;
    if (text == "Warming") return LifecycleState::kWarming;
    if (text == "Ready") return LifecycleState::kReady;
    if (text == "Draining") return LifecycleState::kDraining;
    if (text == "Offline") return LifecycleState::kOffline;
    return invalid("Unknown LifecycleState: " + std::string(text));
}

Result<HealthState> parseHealthState(std::string_view text) {
    if (text == "Healthy") return HealthState::kHealthy;
    if (text == "Degraded") return HealthState::kDegraded;
    if (text == "Unhealthy") return HealthState::kUnhealthy;
    return invalid("Unknown HealthState: " + std::string(text));
}

Result<CircuitState> parseCircuitState(std::string_view text) {
    if (text == "Closed") return CircuitState::kClosed;
    if (text == "Open") return CircuitState::kOpen;
    if (text == "HalfOpen") return CircuitState::kHalfOpen;
    return invalid("Unknown CircuitState: " + std::string(text));
}

bool BackendInfo::supportsModel(std::string_view model) const {
    for (const auto& supported : models) {
        if (supported == model) {
            return true;
        }
    }
    return false;
}

bool BackendInfo::hasCachedPrefix(std::string_view prefix_key) const {
    if (prefix_key.empty()) {
        return false;
    }
    for (const auto& prefix : cached_prefixes) {
        if (prefix == prefix_key) {
            return true;
        }
    }
    return false;
}

bool BackendInfo::supportsRequest(std::string_view model,
                                  std::size_t estimated_input_tokens,
                                  std::size_t max_output_tokens, bool requires_streaming,
                                  bool requires_tools) const {
    if (!supportsModel(model)) {
        return false;
    }
    if (requires_streaming && !capabilities.supports_streaming) {
        return false;
    }
    if (requires_tools && !capabilities.supports_tools) {
        return false;
    }
    if (max_output_tokens > capabilities.max_output_tokens) {
        return false;
    }
    if (estimated_input_tokens > capabilities.max_context_tokens) {
        return false;
    }
    return estimated_input_tokens + max_output_tokens <= capabilities.max_context_tokens;
}

bool BackendInfo::schedulableFor(std::string_view model) const {
    return supportsModel(model) && lifecycle == LifecycleState::kReady &&
           health != HealthState::kUnhealthy && circuit != CircuitState::kOpen &&
           active_leases < capacity;
}

std::string BackendInfo::endpoint() const {
    return host + ":" + std::to_string(port);
}

namespace {

// Input-token discount per unit of prefix affinity. Affinity 1 (whole prompt
// cached) halves the KV charge; affinity 0 charges full price. Capped at half
// because generated output and attention state still grow the cache even when
// the prompt is fully resident.
constexpr double kPrefixHitInputDiscount = 0.5;

}  // namespace

std::size_t effectiveKvDemandTokens(const BackendInfo& /*backend*/,
                                    const PickRequest& request,
                                    double prefix_affinity) {
    // `backend` is intentionally unused: affinity is resolved by the caller
    // (scheduler_core / scheduler_client) so this stays a pure pricing
    // function. Kept in the signature for overload symmetry with the legacy
    // static-prefix path below.
    // Input is charged at (1 - 0.5 * affinity): a backend that already holds
    // the prompt prefix does not allocate for it, but the discount is capped
    // at half because generated output still grows the cache.
    const double discount = kPrefixHitInputDiscount * (prefix_affinity < 0.0 ? 0.0 : prefix_affinity);
    const double input = static_cast<double>(request.estimated_input_tokens) * (1.0 - discount);
    return static_cast<std::size_t>(input) + request.max_output_tokens;
}

std::size_t effectiveKvDemandTokens(const BackendInfo& backend,
                                    const PickRequest& request) {
    // Legacy single-key path: a config-declared static prefix either matches
    // (binary hit, treated as affinity 1) or does not.
    const double legacy_affinity =
        (!request.prefix_cache_key.empty() && backend.hasCachedPrefix(request.prefix_cache_key))
            ? 1.0
            : 0.0;
    return effectiveKvDemandTokens(backend, request, legacy_affinity);
}

bool backendEligibleForRequest(const BackendInfo& backend, const PickRequest& request,
                               std::size_t additional_active) {
    if (!backend.schedulableFor(request.model)) {
        return false;
    }
    if (request.model.empty() || !backend.supportsModel(request.model)) {
        return false;
    }
    // Capability checks use the undiscounted demand. Prefix affinity --
    // whether the learned fractional estimate or the config-declared static
    // key -- is a scheduler-side guess about KV residency, and a wrong guess
    // must not let a request through that the engine will then reject for
    // exceeding its context window. KV pressure and the score still price the
    // request at the discounted demand; only this hard gate uses face value.
    const std::size_t full_demand =
        request.estimated_input_tokens + request.max_output_tokens;
    if (request.estimated_input_tokens > backend.capabilities.max_context_tokens) {
        return false;
    }
    if (full_demand > backend.capabilities.max_context_tokens) {
        return false;
    }
    if (request.requires_streaming && !backend.capabilities.supports_streaming) {
        return false;
    }
    if (request.requires_tools && !backend.capabilities.supports_tools) {
        return false;
    }
    if (request.max_output_tokens > backend.capabilities.max_output_tokens) {
        return false;
    }
    if (additional_active > backend.capacity) {
        return false;
    }
    return backend.active_leases + additional_active < backend.capacity;
}

double backendSchedulingScore(const BackendInfo& backend, const PickRequest& request,
                              std::size_t additional_active, double prefix_affinity) {
    const double capacity = static_cast<double>(backend.capacity);
    const double active_ratio =
        static_cast<double>(backend.active_leases + additional_active) / capacity;
    const double queue_ratio = static_cast<double>(backend.queue_depth) / capacity;
    const double normalized_ttft = backend.ewma_ttft_ms / 1000.0;
    const double degraded_penalty = backend.health == HealthState::kDegraded ? 0.25 : 0.0;
    const double half_open_penalty = backend.circuit == CircuitState::kHalfOpen ? 0.5 : 0.0;

    // Combine the learned block-level affinity with the legacy static key:
    // whichever is more informative wins. A static hit means "the operator
    // pinned this prefix here", which is at least as strong as full affinity.
    const double legacy_affinity =
        (!request.prefix_cache_key.empty() && backend.hasCachedPrefix(request.prefix_cache_key))
            ? 1.0
            : 0.0;
    const double affinity = prefix_affinity > legacy_affinity ? prefix_affinity : legacy_affinity;

    double token_pressure = 0.0;
    if (backend.kv_cache_capacity_tokens > 0U) {
        token_pressure =
            static_cast<double>(backend.kv_cache_used_tokens +
                                effectiveKvDemandTokens(backend, request, affinity)) /
            static_cast<double>(backend.kv_cache_capacity_tokens);
    }

    // Scales linearly with the fraction of the prompt the backend already
    // holds. At full affinity (0.75) this outweighs one full slot of load
    // (active_ratio 1.0) only when the backend is otherwise comparable; at
    // low affinity it is a mild tie-breaker so cold backends still get
    // traffic and warm up.
    const double prefix_bonus = 0.75 * affinity;

    return active_ratio + 0.25 * queue_ratio + 0.5 * normalized_ttft +
           2.0 * backend.recent_error_rate + degraded_penalty + half_open_penalty +
           0.75 * token_pressure - prefix_bonus;
}

double backendSchedulingScore(const BackendInfo& backend, const PickRequest& request,
                              std::size_t additional_active) {
    return backendSchedulingScore(backend, request, additional_active, 0.0);
}

}  // namespace infergate::scheduler
