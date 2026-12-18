#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#include "infergate/scheduler/scheduler_types.h"
#include "nebula/base/noncopyable.h"
#include "nebula/base/result.h"

namespace nebula::net {
class EventLoop;
class EventLoopThread;
}

namespace nebula::rpc {
class RpcChannel;
}

namespace infergate::scheduler {

/**
 * 文件作用：
 *   Proxy 进程中的 Scheduler RPC 客户端。正常情况下向独立 Scheduler 请求
 *   Endpoint；Scheduler 短时不可用时，使用最近的不可变 Snapshot 做本地
 *   Least-Active 降级。
 */
class SchedulerClient final : private nebula::base::NonCopyable,
                              public std::enable_shared_from_this<SchedulerClient> {
  public:
    using PickCallback =
        std::function<void(nebula::base::Result<PickResult>)>;
    using PrefixBlocksCallback =
        std::function<void(nebula::base::Result<PrefixBlocksResult>)>;

    static std::shared_ptr<SchedulerClient> create(
        std::string host, std::uint16_t port,
        std::chrono::milliseconds rpc_timeout = std::chrono::milliseconds(500),
        std::chrono::milliseconds snapshot_max_age =
            std::chrono::milliseconds(3000));
    ~SchedulerClient();

    void start();
    void stop();
    void pickEndpoint(PickRequest request, PickCallback callback);
    void reportCompletion(const PickResult& pick, bool success,
                          std::optional<std::uint64_t> ttft_ms,
                          std::string error_type);
    void reportTelemetry(BackendTelemetryReport report);
    // Precise-mode correction. Invoked on the RPC loop; the callback must hop
    // to the caller's own thread if it touches proxy state. Never falls back
    // to a local snapshot: the LRU being corrected lives in the scheduler.
    void forgetPrefixBlocks(std::string backend_id, std::vector<std::uint64_t> blocks,
                            PrefixBlocksCallback callback);
    // The other direction (vLLM BlockStored): the engine now holds `blocks`.
    void rememberPrefixBlocks(std::string backend_id, std::vector<std::uint64_t> blocks,
                              PrefixBlocksCallback callback);
    // Precise-mode reset (vLLM AllBlocksCleared): empties the backend's learned
    // LRU server-side. No block list -- the caller cannot enumerate the LRU,
    // which is exactly why this is its own RPC and not "forget with an empty
    // list" (an empty list must always mean "nothing", never "everything").
    void clearPrefixBlocks(std::string backend_id, PrefixBlocksCallback callback);

    [[nodiscard]] std::shared_ptr<const BackendSnapshot> cachedSnapshot() const;

  private:
    SchedulerClient(std::string host, std::uint16_t port,
                    std::chrono::milliseconds rpc_timeout,
                    std::chrono::milliseconds snapshot_max_age);
    void initialize();
    void refreshSnapshot();
    [[nodiscard]] nebula::base::Result<PickResult> pickFromLocalSnapshot(
        const PickRequest& request);
    void decrementLocalActive(std::string_view backend_id);
    void trackRemoteLease(const PickResult& pick);
    void renewDueLeases();
    void forgetRemoteLease(std::string_view lease_id);
    void sendCompletion(CompletionReport report, std::size_t retries_remaining,
                        std::chrono::milliseconds retry_delay);
    // Shared body of forgetPrefixBlocks / rememberPrefixBlocks: same wire
    // format, same no-local-fallback rule, only the RPC method name differs.
    void mutatePrefixBlocks(const char* method, std::string backend_id,
                            std::vector<std::uint64_t> blocks,
                            PrefixBlocksCallback callback);

    std::string host_;
    std::uint16_t port_;
    std::chrono::milliseconds rpc_timeout_;
    std::chrono::milliseconds snapshot_max_age_;
    std::unique_ptr<nebula::net::EventLoopThread> loop_thread_;
    nebula::net::EventLoop* loop_{nullptr};
    std::shared_ptr<nebula::rpc::RpcChannel> channel_;

    mutable std::mutex snapshot_mutex_;
    std::shared_ptr<const BackendSnapshot> snapshot_;
    std::chrono::steady_clock::time_point snapshot_refreshed_at_{};
    std::map<std::string, std::size_t, std::less<>> local_active_;

    struct RemoteLease {
        std::chrono::milliseconds ttl{0};
        std::chrono::steady_clock::time_point next_renew{};
    };
    mutable std::mutex remote_lease_mutex_;
    std::unordered_map<std::string, RemoteLease> remote_leases_;

    std::atomic_bool started_{false};
    std::atomic_bool stopping_{false};
};

}  // namespace infergate::scheduler
