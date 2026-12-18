#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "infergate/scheduler/backend_registry.h"
#include "infergate/scheduler/scheduler_types.h"
#include "nebula/base/noncopyable.h"
#include "nebula/base/result.h"
#include "nebula/base/status.h"

namespace infergate::scheduler {

struct LeaseRecord {
    std::string backend_id;
    std::string model;
    std::string request_id;
    // Wall-clock expiry so a record can be persisted and later restored by a
    // successor process. The in-memory store translates this to a steady-clock
    // deadline on insertion; the Redis store maps it onto a key TTL.
    std::chrono::system_clock::time_point expires_at;
};

/**
 * 文件作用：
 *   Lease 的存储抽象。SchedulerCore 把 lease 的增删查改全部委托给 LeaseStore，
 *   自身只负责业务规则（TTL、计数一致性）。默认的 InMemoryLeaseStore 保持原来
 *   纯内存的语义；RedisLeaseStore 把 lease 写入 Redis，使 scheduler 进程崩溃重启
 *   后能恢复 active_leases 计数，避免【后端还在跑、调度器以为它空闲】的超载窗口。
 *
 *   所有方法的语义都是幂等或者条件化的，允许上层在传输错误后安全重试。
 */
class LeaseStore {
  public:
    virtual ~LeaseStore() = default;

    // 插入或覆盖一条 lease。返回该 backend 当前的活跃 lease 数。
    [[nodiscard]] virtual nebula::base::Result<std::size_t> put(
        const std::string& lease_id, LeaseRecord record) = 0;
    // 延长已存在 lease 的过期时间；lease 不存在返回 kNotFound。
    [[nodiscard]] virtual nebula::base::Status renew(std::string_view lease_id,
                                                     std::chrono::milliseconds ttl) = 0;
    // 移除 lease（完成或显式释放），返回被移除的记录以便调用方归因到 backend。
    // lease 不存在返回 kNotFound。
    [[nodiscard]] virtual nebula::base::Result<LeaseRecord> remove(
        std::string_view lease_id) = 0;
    // 移除所有已过期的 lease，返回被移除的记录（expires_at 未定义）以便调用方
    // 归因到 backend 并清理按 request_id 挂起的副作用（如前缀块学习）。
    [[nodiscard]] virtual std::vector<LeaseRecord> reapExpired() = 0;
    // 当前活跃 lease 数（用于可观测性与测试）。
    [[nodiscard]] virtual std::size_t size() const = 0;
    // 恢复持久化的 lease，返回每个 backend 的活跃计数，供调用方重建
    // active_leases。仅在进程启动、尚未服务任何 RPC 时调用。
    [[nodiscard]] virtual nebula::base::Result<
        std::unordered_map<std::string, std::size_t>> restore() = 0;
};

class InMemoryLeaseStore final : public LeaseStore {
  public:
    explicit InMemoryLeaseStore(std::chrono::milliseconds default_ttl);
    [[nodiscard]] nebula::base::Result<std::size_t> put(
        const std::string& lease_id, LeaseRecord record) override;
    [[nodiscard]] nebula::base::Status renew(std::string_view lease_id,
                                             std::chrono::milliseconds ttl) override;
    [[nodiscard]] nebula::base::Result<LeaseRecord> remove(
        std::string_view lease_id) override;
    [[nodiscard]] std::vector<LeaseRecord> reapExpired() override;
    [[nodiscard]] std::size_t size() const override;
    [[nodiscard]] nebula::base::Result<std::unordered_map<std::string, std::size_t>>
    restore() override;

  private:
    struct Entry {
        LeaseRecord record;
        std::chrono::steady_clock::time_point steady_deadline;
    };
    [[nodiscard]] bool expiredLocked(const Entry& entry) const;

    const std::chrono::milliseconds default_ttl_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Entry> entries_;
};

/**
 * 文件作用：
 *   实现 InferScheduler 的核心控制面逻辑：后端选择、Lease 创建、完成上报和
 *   TTL 过期回收。它不转发 Prompt 或 Token。
 */
class SchedulerCore final : private nebula::base::NonCopyable {
  public:
    // Default must match SchedulerConfig::lease_ttl so a SchedulerCore built
    // without an explicit TTL (tests, embedders) behaves like the production
    // config loader. Previously these diverged (1500ms vs 5000ms), which made
    // the reaper run 3.3x more aggressively in unit tests than in production.
    explicit SchedulerCore(std::chrono::milliseconds lease_ttl =
                               std::chrono::milliseconds(5000),
                           std::string scheduler_instance_id = {},
                           std::shared_ptr<LeaseStore> lease_store = nullptr);

    // 从持久化存储恢复 lease 并把 active_leases 重建到 backend 注册表。必须在
    // replaceBackends 之后、服务任何 PickEndpoint 之前调用一次。
    [[nodiscard]] nebula::base::Status restoreLeases();
    [[nodiscard]] nebula::base::Status replaceBackends(
        std::vector<BackendInfo> backends);
    [[nodiscard]] nebula::base::Result<PickResult> pickEndpoint(
        const PickRequest& request);
    [[nodiscard]] nebula::base::Status completeLease(
        const CompletionReport& report);
    [[nodiscard]] nebula::base::Status renewLease(std::string_view lease_id);
    [[nodiscard]] nebula::base::Status reportTelemetry(
        const BackendTelemetryReport& report);
    // Precise-mode correction entry point. Validates then delegates to the
    // registry; see BackendRegistry::forgetPrefixBlocks.
    [[nodiscard]] nebula::base::Result<PrefixBlocksResult> forgetPrefixBlocks(
        std::string_view backend_id, const std::vector<std::uint64_t>& blocks);
    // The other direction (vLLM BlockStored): the engine now holds `blocks`.
    [[nodiscard]] nebula::base::Result<PrefixBlocksResult> rememberPrefixBlocks(
        std::string_view backend_id, const std::vector<std::uint64_t>& blocks);
    // Precise-mode reset: empties the backend's learned prefix LRU. Maps a
    // vLLM AllBlocksCleared event; see BackendRegistry::clearPrefixBlocks.
    [[nodiscard]] nebula::base::Result<PrefixBlocksResult> clearPrefixBlocks(
        std::string_view backend_id);
    [[nodiscard]] std::size_t reapExpiredLeases();

    [[nodiscard]] std::shared_ptr<const BackendSnapshot> snapshot() const;
    [[nodiscard]] std::size_t activeLeaseCount() const;

  private:
    [[nodiscard]] std::string nextLeaseId();

    BackendRegistry registry_;
    const std::chrono::milliseconds lease_ttl_;
    // Every scheduler process owns a distinct lease namespace. This fences
    // stale renew/complete messages from a previous process incarnation even
    // when the monotonic sequence counter restarts from one.
    const std::string scheduler_instance_id_;
    std::shared_ptr<LeaseStore> lease_store_;
    std::atomic_uint64_t next_lease_id_{1U};
};

}  // namespace infergate::scheduler
