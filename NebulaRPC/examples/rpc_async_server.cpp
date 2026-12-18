#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#include "nebula/base/result.h"
#include "nebula/base/status.h"
#include "nebula/net/event_loop.h"
#include "nebula/net/inet_address.h"
#include "nebula/rpc/rpc_server.h"

namespace {

nebula::net::EventLoop* global_loop = nullptr;

void signalHandler(int) {
    if (global_loop != nullptr) {
        global_loop->quit();
    }
}

std::uint16_t parsePort(int argc, char* argv[]) {
    if (argc < 2) {
        return 18894;
    }
    const int port = std::stoi(argv[1]);
    if (port <= 0 || port > 65535) {
        throw std::invalid_argument("端口必须在 1 到 65535 之间");
    }
    return static_cast<std::uint16_t>(port);
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        const std::uint16_t port = parsePort(argc, argv);
        nebula::net::EventLoop loop;
        global_loop = &loop;
        std::signal(SIGINT, signalHandler);
        std::signal(SIGTERM, signalHandler);

        nebula::rpc::RpcServer server(&loop, nebula::net::InetAddress(port),
                                      "NebulaAsyncRpcExample");
        server.setThreadCount(2);
        server.setWorkerThreadCount(2);
        server.setWorkerQueueCapacity(64);

        auto status = server.registerMethod(
            "AsyncService", "Echo",
            [](std::string_view payload, const nebula::rpc::RpcRequestContext&)
                -> nebula::base::Result<std::string> {
                return "async:" + std::string(payload);
            });
        if (!status.ok()) {
            throw std::runtime_error(status.toString());
        }

        status = server.registerMethod(
            "AsyncService", "CooperativeSlow",
            [](std::string_view payload, const nebula::rpc::RpcRequestContext& context)
                -> nebula::base::Result<std::string> {
                for (int step = 0; step < 200; ++step) {
                    if (context.isCancellationRequested() || context.deadlineExceeded()) {
                        std::cout << "服务端业务观察到取消 request_id="
                                  << context.request_id << std::endl;
                        return nebula::base::Status(
                            nebula::base::StatusCode::kCancelled,
                            "CooperativeSlow 在检查点停止");
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                return "slow:" + std::string(payload);
            });
        if (!status.ok()) {
            throw std::runtime_error(status.toString());
        }

        server.start();
        std::cout << "NebulaRPC 异步/协程示例服务已启动，监听端口 " << port
                  << std::endl;
        loop.loop();
        global_loop = nullptr;
        return EXIT_SUCCESS;
    } catch (const std::exception& exception) {
        std::cerr << "异步 RPC 示例服务启动失败: " << exception.what() << '\n';
        return EXIT_FAILURE;
    }
}
