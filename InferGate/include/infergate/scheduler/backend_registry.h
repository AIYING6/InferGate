#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "infergate/scheduler/prefix_cache_lru.h"
#include "infergate/scheduler/scheduler_types.h"
#include "nebula/base/noncopyable.h"
#include "nebula/base/result.h"
#include "nebula/base/status.h"

namespace infergate::scheduler {

struct TransparentStringHash {
    using is_transparent = void;

    std::size_t operator()(std::string_view value) const noexcept {
        return std::hash<std::string_view>{}(value);
    }
    std::size_t operator()(const std::string& value) const noexcept {
        return (*this)(std::string_view(value));
    }
};

struct BackendReservation {
    BackendInfo backend;
    std::uint64_t snapshot_version{0U};
    // Estimated fraction of request.prefix_blocks the selected backend already
    // holds in its learned prefix LRU (0 when the LRU is disabled or empty).
    double prefix_affinity{0.0};
};

/**
 * Stores mutable scheduler state while publishing immutable snapshots to readers.
 *
 * Hot-path reservations use prebuilt model/id indexes and only mark the snapshot
 * dirty. The O(N) immutable snapshot copy is materialized lazily by snapshot(),
 * so every request does not copy the complete backend vector.
 *
 * Prefix-cache knowledge is kept beside BackendInfo rather than inside it:
 * BackendInfo is a value type that gets copied into snapshots and serialized on
 * the wire, so an LRU with list iterators cannot live there. Each backend owns
 * one PrefixCacheLru sized from kv_cache_capacity_tokens (block = 64 rendered
 * bytes ≈ 16 tokens). Blocks are learned only when a request completes
 * successfully; expired or failed leases never pollute the LRU.
 */
class BackendRegistry final : private nebula::base::NonCopyable {
  public:
    BackendRegistry();

    [[nodiscard]] nebula::base::Status replaceBackends(
        std::vector<BackendInfo> backends);
    [[nodiscard]] nebula::base::Result<BackendReservation> reserveBest(
        const PickRequest& request);
    [[nodiscard]] nebula::base::Result<BackendInfo> reserveBest(
        std::string_view model);
    // `request_id` identifies the pending prefix-block chain captured at
    // reserveBest time. The chain is written into the backend's prefix LRU
    // only when `learn_prefix` is true; otherwise it is discarded.
    // `success` drives the error-rate EWMA on its own. The two are separate
    // because a request the gateway terminated on the client's behalf is
    // neutral for backend health but may never have reached the engine, so
    // its KV residency is unknown and must not be learned.
    // Unknown/expired request IDs are tolerated (the lease was reaped before
    // completion).
    [[nodiscard]] nebula::base::Status completeReservation(
        std::string_view backend_id, std::string_view request_id, bool success,
        std::optional<std::uint64_t> ttft_ms, bool learn_prefix = true);
    // Reaps a lease that never completed. Pending prefix blocks are dropped
    // without being learned: an unfinished request's KV state is unknown.
    [[nodiscard]] nebula::base::Status releaseExpiredReservation(
        std::string_view backend_id, std::string_view request_id = {});
    // 启动时把持久化 lease 恢复成 active_leases 计数。只应在进程启动、尚未服务
    // 任何 PickEndpoint 之前调用；重复调用会累加，调用方负责保证只调一次。
    [[nodiscard]] nebula::base::Status restoreActiveLeases(
        std::string_view backend_id, std::size_t count);
    [[nodiscard]] nebula::base::Status updateStates(
        std::string_view backend_id, LifecycleState lifecycle, HealthState health,
        CircuitState circuit);
    [[nodiscard]] nebula::base::Status updateTelemetry(
        const BackendTelemetryReport& report);
    // Precise-mode correction: drop `blocks` from the backend's learned prefix
    // LRU. Returns how many were actually resident and how many remain.
    // Unknown backend_id is kNotFound; an absent block is silently skipped so
    // the call is idempotent for feed replay.
    [[nodiscard]] nebula::base::Result<PrefixBlocksResult> forgetPrefixBlocks(
        std::string_view backend_id, const std::vector<std::uint64_t>& blocks);
    // Precise-mode correction in the other direction: the engine now holds
    // `blocks` (vLLM BlockStored). Inserts them into the learned LRU, evicting
    // by LRU age if that pushes it over capacity -- which mirrors what the
    // engine itself must have done. Returns how many were newly inserted.
    [[nodiscard]] nebula::base::Result<PrefixBlocksResult> rememberPrefixBlocks(
        std::string_view backend_id, const std::vector<std::uint64_t>& blocks);
    // Precise-mode reset (vLLM AllBlocksCleared): empties the backend's learned
    // LRU in one step, server-side. Unlike forgetPrefixBlocks this needs no
    // block list -- the point is that the caller (a feed adapter) cannot
    // enumerate the LRU, and a enumerate-then-forget on its side would race
    // with concurrent BlockStored events. `forgotten` is the number of blocks
    // that were resident; 0 means the LRU was already empty, which is a
    // normal outcome (two clears with no traffic in between), not an error.
    [[nodiscard]] nebula::base::Result<PrefixBlocksResult> clearPrefixBlocks(
        std::string_view backend_id);

    [[nodiscard]] std::shared_ptr<const BackendSnapshot> snapshot() const;

  private:
    [[nodiscard]] static nebula::base::Status validateBackend(
        const BackendInfo& backend);
    [[nodiscard]] BackendInfo* findBackendLocked(std::string_view backend_id);
    void rebuildIndexesLocked();
    [[nodiscard]] std::uint64_t markStateChangedLocked();

    mutable std::mutex mutex_;
    std::vector<BackendInfo> backends_;
    std::unordered_map<std::string, std::size_t, TransparentStringHash, std::equal_to<>>
        backend_index_;
    std::unordered_map<std::string, std::vector<std::size_t>> model_index_;
    // Learned prefix blocks per backend; parallel to backends_ by backend_id.
    std::unordered_map<std::string, PrefixCacheLru, TransparentStringHash, std::equal_to<>>
        prefix_lrus_;
    // request_id -> block chain awaiting completion. Populated by reserveBest,
    // consumed by completeReservation / releaseExpiredReservation.
    std::unordered_map<std::string, std::vector<std::uint64_t>, TransparentStringHash,
                       std::equal_to<>>
        pending_prefix_blocks_;
    std::atomic_uint64_t version_{0U};
    mutable std::atomic<std::shared_ptr<const BackendSnapshot>> snapshot_;
};

}  // namespace infergate::scheduler
