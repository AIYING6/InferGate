#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "infergate/redis/redis_client.h"
#include "infergate/scheduler/scheduler_core.h"
#include "nebula/base/result.h"

namespace infergate::redis {

/**
 * 文件作用：
 *   把 Scheduler 的 lease 表持久化到 Redis，使 scheduler 进程崩溃重启后能恢复
 *   active_leases 计数，避免【后端还在跑、调度器以为它空闲】的超载窗口。
 *
 *   存储布局（每个 lease 两个 key）：
 *     {prefix}:lease:{lease_id}           string  JSON{backend_id, model,
 *                                                  request_id, expires_at_ms}
 *     {prefix}:leases                     zset    score = expires_at_ms,
 *                                                  member = lease_id
 *
 *   为什么不用 Redis 原生 TTL 自动过期 lease key：SchedulerCore 需要知道
 *   【哪个 backend 的 lease 过期了】才能递减注册表里的 active_leases。若让 Redis
 *   静默过期 key，scheduler 就丢失了归因信息，计数会永久漂移。因此 reap 由
 *   scheduler 主导：ZRANGEBYSCORE 按到期时间取回 lease_id，再原子地读详情 +
 *   删除。lease key 仍设一个远大于 lease_ttl 的保护 TTL（kGuardTtlMultiplier），
 *   只用于清理 scheduler 长时间宕机留下的残骸，正常路径永远走不到它。
 *
 *   一致性契约：
 *     - put/renew/remove 全部是幂等或条件化的，可安全经过 commandWithRetry。
 *     - restore() 使用 SCAN（非 KEYS）以免阻塞 Redis；返回的计数是某时刻的
 *       快照，调用方必须保证只在启动时调用一次。
 *     - Redis 不可用时 put 返回 kUnavailable，SchedulerCore 会回滚 registry 的
 *       预留，宁可拒绝新请求也不虚报容量。
 */
class RedisLeaseStore final : public scheduler::LeaseStore {
  public:
    RedisLeaseStore(std::shared_ptr<CommandExecutor> executor,
                    std::string key_prefix);
    ~RedisLeaseStore() override = default;

    [[nodiscard]] nebula::base::Result<std::size_t> put(
        const std::string& lease_id, scheduler::LeaseRecord record) override;
    [[nodiscard]] nebula::base::Status renew(std::string_view lease_id,
                                             std::chrono::milliseconds ttl) override;
    [[nodiscard]] nebula::base::Result<scheduler::LeaseRecord> remove(
        std::string_view lease_id) override;
    [[nodiscard]] std::vector<scheduler::LeaseRecord> reapExpired() override;
    [[nodiscard]] std::size_t size() const override;
    [[nodiscard]] nebula::base::Result<std::unordered_map<std::string, std::size_t>>
    restore() override;

  private:
    [[nodiscard]] std::string leaseKey(std::string_view lease_id) const;
    [[nodiscard]] std::string indexKey() const;

    std::shared_ptr<CommandExecutor> executor_;
    std::string key_prefix_;
};

}  // namespace infergate::redis
