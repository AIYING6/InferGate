#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "infergate/scheduler/scheduler_core.h"
#include "nebula/base/noncopyable.h"
#include "nebula/net/timer.h"

namespace nebula::net {
class EventLoop;
}

namespace nebula::rpc {
class RpcServer;
}

namespace infergate::scheduler {

/**
 * 文件作用：
 *   将 SchedulerCore 暴露为 NebulaRPC 服务。Proxy 只通过控制面 RPC 获取
 *   Endpoint 与 Lease；Token 数据流不经过本进程。
 */
class SchedulerServer final : private nebula::base::NonCopyable {
  public:
    SchedulerServer(nebula::net::EventLoop* loop, std::uint16_t listen_port,
                    std::shared_ptr<SchedulerCore> core);
    ~SchedulerServer();

    void start();

    // Close the RPC listening socket so proxies fail over to another
    // scheduler instance on the next reconnect instead of queuing calls on
    // one that is shutting down. Established RPC connections keep working
    // until they close on their own. Must be called in the loop thread.
    void stopAccepting();

    // Number of RPC handlers currently executing on the worker pool. Used by
    // the owner's drain loop to decide when it is safe to quit.
    [[nodiscard]] std::size_t activeCallCount() const;

  private:
    nebula::net::EventLoop* loop_;
    std::shared_ptr<SchedulerCore> core_;
    std::unique_ptr<nebula::rpc::RpcServer> rpc_server_;
    nebula::net::TimerId lease_reaper_timer_;
    bool started_{false};
};

}  // namespace infergate::scheduler
