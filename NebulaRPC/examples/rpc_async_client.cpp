#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#include "nebula/base/result.h"
#include "nebula/coroutine/task.h"
#include "nebula/net/event_loop_thread.h"
#include "nebula/net/inet_address.h"
#include "nebula/rpc/rpc_channel.h"

namespace {

std::uint16_t parsePort(int argc, char* argv[]) {
    if (argc < 3) {
        return 18894;
    }
    const int port = std::stoi(argv[2]);
    if (port <= 0 || port > 65535) {
        throw std::invalid_argument("端口必须在 1 到 65535 之间");
    }
    return static_cast<std::uint16_t>(port);
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

nebula::coroutine::Task<nebula::base::Result<nebula::rpc::RpcResponse>>
coroutineEcho(const std::shared_ptr<nebula::rpc::RpcChannel>& channel) {
    auto response = co_await channel->coCall("AsyncService", "Echo", "coroutine",
                                             std::chrono::seconds(1));
    co_return response;
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        const std::string ip = argc >= 2 ? argv[1] : "127.0.0.1";
        const std::uint16_t port = parsePort(argc, argv);

        nebula::net::EventLoopThread io_thread({}, "rpc-async-client-io");
        auto* io_loop = io_thread.startLoop();
        auto channel = nebula::rpc::RpcChannel::create(
            io_loop, nebula::net::InetAddress(ip, port), "AsyncRpcChannel");
        channel->connect();
        require(channel->waitUntilConnected(std::chrono::seconds(2)),
                "异步客户端等待连接超时");

        std::mutex callback_mutex;
        std::condition_variable callback_condition;
        std::optional<nebula::base::Result<nebula::rpc::RpcResponse>> callback_result;
        std::thread::id callback_thread;

        (void)channel->callAsync(
            "AsyncService", "Echo", "callback", std::chrono::seconds(1),
            [&](nebula::base::Result<nebula::rpc::RpcResponse> result) {
                {
                    std::lock_guard lock(callback_mutex);
                    callback_thread = std::this_thread::get_id();
                    callback_result.emplace(std::move(result));
                }
                callback_condition.notify_one();
            });

        {
            std::unique_lock lock(callback_mutex);
            require(callback_condition.wait_for(lock, std::chrono::seconds(2), [&] {
                        return callback_result.has_value();
                    }),
                    "回调异步调用没有完成");
        }
        require(callback_result->ok(), "回调异步 Echo 失败");
        require(callback_result->value().payload == "async:callback",
                "回调异步 Echo 响应错误");
        require(callback_thread != std::this_thread::get_id(),
                "RPC 回调不应在阻塞等待的 main 线程执行");
        std::cout << "回调异步调用成功: " << callback_result->value().payload << '\n';

        std::mutex cancel_mutex;
        std::condition_variable cancel_condition;
        std::optional<nebula::base::Result<nebula::rpc::RpcResponse>> cancel_result;
        auto cancel_handle = channel->callAsync(
            "AsyncService", "CooperativeSlow", "cancel-me", std::chrono::seconds(2),
            [&](nebula::base::Result<nebula::rpc::RpcResponse> result) {
                {
                    std::lock_guard lock(cancel_mutex);
                    cancel_result.emplace(std::move(result));
                }
                cancel_condition.notify_one();
            });
        require(cancel_handle.valid(), "主动取消句柄无效");
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        cancel_handle.cancel();
        {
            std::unique_lock lock(cancel_mutex);
            require(cancel_condition.wait_for(lock, std::chrono::seconds(2), [&] {
                        return cancel_result.has_value();
                    }),
                    "主动取消回调没有完成");
        }
        require(!cancel_result->ok(), "主动取消不应返回成功");
        require(cancel_result->status().code() ==
                    nebula::base::StatusCode::kCancelled,
                "主动取消应返回 CANCELLED");
        std::cout << "主动取消成功: " << cancel_result->status().toString() << '\n';

        auto deadline_result = channel->call(
            "AsyncService", "CooperativeSlow", "deadline",
            std::chrono::milliseconds(50));
        require(!deadline_result.ok(), "Deadline 调用不应成功");
        require(deadline_result.status().code() ==
                    nebula::base::StatusCode::kDeadlineExceeded,
                "Deadline 调用应返回 DEADLINE_EXCEEDED");
        std::cout << "EventLoop Timer Deadline 生效: "
                  << deadline_result.status().toString() << '\n';

        auto coroutine_result =
            nebula::coroutine::syncWait(coroutineEcho(channel));
        require(coroutine_result.ok(), "协程 Echo 调用失败");
        require(coroutine_result.value().payload == "async:coroutine",
                "协程 Echo 响应错误");
        std::cout << "C++20 co_await 调用成功: "
                  << coroutine_result.value().payload << '\n';

        require(channel->pendingCallCount() == 0U,
                "异步、取消和协程调用完成后 PendingCallTable 应为空");
        channel->disconnect();
        require(channel->waitUntilDisconnected(std::chrono::seconds(2)),
                "等待异步 RPC 连接关闭超时");
        channel.reset();

        std::cout << "NebulaRPC Deadline/CANCEL/Worker/协程集成演示成功。"
                  << std::endl;
        return EXIT_SUCCESS;
    } catch (const std::exception& exception) {
        std::cerr << "异步 RPC 客户端运行失败: " << exception.what() << '\n';
        return EXIT_FAILURE;
    }
}
