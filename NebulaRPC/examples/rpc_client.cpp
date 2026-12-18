#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "nebula/base/status.h"
#include "nebula/net/event_loop_thread.h"
#include "nebula/net/inet_address.h"
#include "nebula/rpc/rpc_channel.h"

namespace {

std::uint16_t parsePort(int argc, char* argv[]) {
    if (argc < 3) {
        return 18892;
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

}  // namespace

int main(int argc, char* argv[]) {
    try {
        const std::string ip = argc >= 2 ? argv[1] : "127.0.0.1";
        const std::uint16_t port = parsePort(argc, argv);

        nebula::net::EventLoopThread io_thread({}, "rpc-client-io");
        nebula::net::EventLoop* io_loop = io_thread.startLoop();
        auto channel = nebula::rpc::RpcChannel::create(
            io_loop, nebula::net::InetAddress(ip, port), "ExampleRpcChannel");
        channel->connect();
        require(channel->waitUntilConnected(std::chrono::seconds(2)),
                "等待服务端连接超时");

        nebula::rpc::RpcCallOptions options;
        options.trace_id = "demo-trace-001";
        options.idempotent = true;
        options.caller = "nebula_rpc_client";

        auto echo = channel->call("DemoService", "Echo", "hello-rpc",
                                  std::chrono::seconds(1), options);
        require(echo.ok(), "Echo 调用失败: " + echo.status().toString());
        require(echo.value().payload == "echo:hello-rpc", "Echo 响应内容错误");
        std::cout << "Echo 响应: " << echo.value().payload
                  << "，服务端耗时 " << echo.value().metadata.server_elapsed_us << " us\n";

        auto add = channel->call("MathService", "Add", "7,35", std::chrono::seconds(1));
        require(add.ok(), "Add 调用失败: " + add.status().toString());
        require(add.value().payload == "42", "Add 响应不是 42");
        std::cout << "Add 响应: 7 + 35 = " << add.value().payload << '\n';

        auto missing = channel->call("DemoService", "Missing", "",
                                      std::chrono::seconds(1));
        require(!missing.ok(), "不存在的方法不应该调用成功");
        require(missing.status().code() == nebula::base::StatusCode::kNotFound,
                "不存在的方法应返回 NOT_FOUND");
        std::cout << "不存在方法返回: " << missing.status().toString() << '\n';

        auto slow = channel->call("DemoService", "SlowEcho", "late",
                                   std::chrono::milliseconds(30));
        require(!slow.ok(), "SlowEcho 应当超时");
        require(slow.status().code() == nebula::base::StatusCode::kDeadlineExceeded,
                "SlowEcho 应返回 DEADLINE_EXCEEDED");
        std::cout << "超时调用返回: " << slow.status().toString() << '\n';

        // 等待迟到响应抵达，验证它不会错误完成后续请求。
        std::this_thread::sleep_for(std::chrono::milliseconds(180));
        auto after_timeout = channel->call("DemoService", "Echo", "after-timeout",
                                           std::chrono::seconds(1));
        require(after_timeout.ok(), "超时后的下一次调用失败");
        require(after_timeout.value().payload == "echo:after-timeout",
                "迟到响应污染了下一次调用");

        constexpr int kConcurrentCalls = 20;
        std::atomic_int successful_calls{0};
        std::vector<std::thread> workers;
        workers.reserve(kConcurrentCalls);
        for (int index = 0; index < kConcurrentCalls; ++index) {
            workers.emplace_back([channel, index, &successful_calls] {
                const std::string payload = "parallel-" + std::to_string(index);
                auto response = channel->call("DemoService", "Echo", payload,
                                              std::chrono::seconds(2));
                if (response.ok() && response.value().payload == "echo:" + payload) {
                    successful_calls.fetch_add(1);
                }
            });
        }
        for (auto& worker : workers) {
            worker.join();
        }
        require(successful_calls.load() == kConcurrentCalls,
                "并发 RPC 响应匹配失败");
        require(channel->pendingCallCount() == 0U, "调用结束后 PendingCallTable 应为空");
        std::cout << "并发调用成功: " << successful_calls.load() << '/' << kConcurrentCalls
                  << '\n';

        channel->disconnect();
        require(channel->waitUntilDisconnected(std::chrono::seconds(2)),
                "等待 RPC 连接关闭超时");
        channel.reset();

        std::cout << "NebulaRPC 真实方法调用集成演示成功。" << std::endl;
        return EXIT_SUCCESS;
    } catch (const std::exception& exception) {
        std::cerr << "NebulaRPC 客户端运行失败: " << exception.what() << '\n';
        return EXIT_FAILURE;
    }
}
