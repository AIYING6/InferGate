#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "nebula/base/result.h"

namespace infergate::scheduler {

/**
 * 文件作用：
 *   定义 InferScheduler 与 Proxy 共同使用的数据模型和 JSON 编解码接口。
 *
 *   控制面与数据面、不可变 Snapshot、Lease、后端生命周期、健康状态、熔断状态。
 */
enum class LifecycleState {
    kStarting,
    kWarming,
    kReady,
    kDraining,
    kOffline,
};

enum class HealthState {
    kHealthy,
    kDegraded,
    kUnhealthy,
};

enum class CircuitState {
    kClosed,
    kOpen,
    kHalfOpen,
};

std::string_view lifecycleStateName(LifecycleState state) noexcept;
std::string_view healthStateName(HealthState state) noexcept;
std::string_view circuitStateName(CircuitState state) noexcept;

nebula::base::Result<LifecycleState> parseLifecycleState(std::string_view text);
nebula::base::Result<HealthState> parseHealthState(std::string_view text);
nebula::base::Result<CircuitState> parseCircuitState(std::string_view text);

struct BackendCapabilities {
    std::size_t max_context_tokens{8192U};
    std::size_t max_output_tokens{2048U};
    bool supports_streaming{true};
    bool supports_tools{false};
};

struct BackendInfo {
    std::string backend_id;
    std::string host;
    std::uint16_t port{0};
    std::vector<std::string> models;
    std::size_t capacity{1U};
    std::size_t active_leases{0U};
    std::size_t queue_depth{0U};
    double ewma_ttft_ms{500.0};
    double recent_error_rate{0.0};
    BackendCapabilities capabilities{};
    std::size_t kv_cache_capacity_tokens{0U};
    std::size_t kv_cache_used_tokens{0U};
    std::vector<std::string> cached_prefixes;
    LifecycleState lifecycle{LifecycleState::kReady};
    HealthState health{HealthState::kHealthy};
    CircuitState circuit{CircuitState::kClosed};

    [[nodiscard]] bool supportsModel(std::string_view model) const;
    [[nodiscard]] bool hasCachedPrefix(std::string_view prefix_key) const;
    [[nodiscard]] bool supportsRequest(std::string_view model,
                                       std::size_t estimated_input_tokens,
                                       std::size_t max_output_tokens,
                                       bool requires_streaming,
                                       bool requires_tools) const;
    [[nodiscard]] bool schedulableFor(std::string_view model) const;
    [[nodiscard]] std::string endpoint() const;
};

struct BackendSnapshot {
    std::uint64_t version{0U};
    std::vector<BackendInfo> backends;
};

struct SchedulerRedisConfig {
    bool enabled{false};
    std::string host{"127.0.0.1"};
    std::uint16_t port{6379U};
    std::string password;
    int database{0};
    std::string key_prefix{"infergate"};
};

struct SchedulerConfig {
    std::chrono::milliseconds lease_ttl{5000};
    std::vector<BackendInfo> backends;
    // Optional: when enabled, the scheduler persists leases to Redis so a
    // crash-restart can restore active_leases instead of assuming an idle
    // fleet (see RedisLeaseStore).
    SchedulerRedisConfig redis;
};

struct PickRequest {
    PickRequest() = default;
    PickRequest(std::string model_value, std::string request_id_value)
        : model(std::move(model_value)), request_id(std::move(request_id_value)) {}

    std::string model;
    std::string request_id;
    std::size_t estimated_input_tokens{0U};
    std::size_t max_output_tokens{0U};
    bool requires_streaming{false};
    bool requires_tools{false};
    // Legacy single-key form: matches BackendInfo::cached_prefixes verbatim.
    // Kept for config-declared static prefixes and wire compatibility.
    std::string prefix_cache_key;
    // Block-hash chain of the rendered prompt (see openai::prefixCacheBlocks).
    // Block i's hash covers blocks 0..i, so the array names every prefix of
    // the prompt. The scheduler matches it against each backend's
    // PrefixCacheLru to obtain a fractional affinity in [0, 1].
    std::vector<std::uint64_t> prefix_blocks;
};

struct PickResult {
    std::string backend_id;
    std::string endpoint;
    std::string host;
    std::uint16_t port{0};
    std::string lease_id;
    std::chrono::milliseconds lease_ttl{0};
    std::uint64_t policy_version{0U};
    // Backend health/circuit degradation selected by the remote or local scheduler.
    bool degraded{false};
    // True only when the Proxy selected this endpoint from its local snapshot
    // because the remote Scheduler RPC was unavailable/invalid. Lease ownership
    // must never be inferred from `degraded`: a remote degraded backend still
    // owns a real Scheduler lease that requires renew/complete RPCs.
    bool local_fallback{false};
    // True when the chosen backend holds any part of the request's prefix
    // (prefix_affinity > 0). Kept as a bool for the wire format.
    bool prefix_cache_affinity{false};
    // Fraction of the request's prefix blocks the chosen backend holds as a
    // contiguous prefix, in [0, 1]. 0 = cache cold, 1 = entire prompt cached.
    double prefix_affinity{0.0};
    double token_pressure{0.0};
};

[[nodiscard]] bool backendEligibleForRequest(const BackendInfo& backend,
                                             const PickRequest& request,
                                             std::size_t additional_active = 0U);
// KV tokens a request will actually need on this backend. Input is charged at
// (1 - 0.5 * affinity): a backend that already holds the prefix does not need
// to allocate for it, but the discount is capped at half because generated
// output and attention state still grow the cache.
[[nodiscard]] std::size_t effectiveKvDemandTokens(const BackendInfo& backend,
                                                  const PickRequest& request,
                                                  double prefix_affinity);
[[nodiscard]] std::size_t effectiveKvDemandTokens(const BackendInfo& backend,
                                                  const PickRequest& request);
[[nodiscard]] double backendSchedulingScore(const BackendInfo& backend,
                                            const PickRequest& request,
                                            std::size_t additional_active = 0U,
                                            double prefix_affinity = 0.0);

// Whether a backend HTTP rejection should be charged to the backend's health
// (EWMA error rate, circuit breaker). Request-side 4xx (bad prompt, unknown
// model, context too long) means the backend is working correctly and is NOT
// a failure signal; 429 and 5xx are genuine capacity/health signals and are.
// This mirrors the "client disconnect is not backend failure" rule used for
// gateway-side terminations (client_cancelled / slow_client).
[[nodiscard]] constexpr bool backendRejectionCountsAsFailure(int status_code) noexcept {
    return status_code == 429 || status_code >= 500;
}

struct BackendTelemetryReport {
    std::string backend_id;
    std::optional<std::size_t> queue_depth;
    std::optional<std::size_t> kv_cache_used_tokens;
    std::optional<std::vector<std::string>> cached_prefixes;
};

struct CompletionReport {
    std::string lease_id;
    bool success{false};
    std::optional<std::uint64_t> ttft_ms;
    std::string error_type;
};

// Precise-mode correction: "this backend's block table now looks like this
// for these prefix blocks". The estimated mode learns blocks from completions
// and can only evict them by LRU age; this report lets an external observer
// (a vLLM BlockStored / BlockRemoved feed, an operator, a peer gateway) push
// the learned LRU toward the engine's real state without touching scoring.
// Idempotent in both directions: forgetting an absent block is a no-op, and
// remembering a resident block only refreshes its recency.
struct PrefixBlocksReport {
    std::string backend_id;
    std::vector<std::uint64_t> blocks;
};

// What the scheduler did with a PrefixBlocksReport. `forgotten` counts blocks
// that were actually resident and are now gone; `remembered` counts blocks
// that were newly inserted (an already-resident block is not counted, so 0
// means the estimate was already right); `remaining` is the LRU size after.
// Exactly one of forgotten / remembered is non-zero depending on which
// operation was applied; the other is left at 0.
struct PrefixBlocksResult {
    std::string backend_id;
    std::size_t forgotten{0U};
    std::size_t remembered{0U};
    std::size_t remaining{0U};
};

nebula::base::Result<SchedulerConfig> loadSchedulerConfig(const std::string& path);

std::string encodePickRequest(const PickRequest& request);
nebula::base::Result<PickRequest> decodePickRequest(std::string_view payload);
std::string encodePickResult(const PickResult& result);
nebula::base::Result<PickResult> decodePickResult(std::string_view payload);

std::string encodeCompletionReport(const CompletionReport& report);
nebula::base::Result<CompletionReport> decodeCompletionReport(std::string_view payload);
std::string encodeBackendTelemetryReport(const BackendTelemetryReport& report);
nebula::base::Result<BackendTelemetryReport> decodeBackendTelemetryReport(
    std::string_view payload);
std::string encodePrefixBlocksReport(const PrefixBlocksReport& report);
nebula::base::Result<PrefixBlocksReport> decodePrefixBlocksReport(
    std::string_view payload);
std::string encodePrefixBlocksResult(const PrefixBlocksResult& result);
nebula::base::Result<PrefixBlocksResult> decodePrefixBlocksResult(
    std::string_view payload);

std::string encodeBackendSnapshot(const BackendSnapshot& snapshot);
nebula::base::Result<BackendSnapshot> decodeBackendSnapshot(std::string_view payload);

}  // namespace infergate::scheduler
