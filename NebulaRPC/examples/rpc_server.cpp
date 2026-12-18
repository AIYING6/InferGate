#include <algorithm>
#include <chrono>
#include <cctype>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#include "nebula/base/result.h"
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
        return 18892;
    }
    const int port = std::stoi(argv[1]);
    if (port <= 0 || port > 65535) {
        throw std::invalid_argument("端口必须在 1 到 65535 之间");
    }
    return static_cast<std::uint16_t>(port);
}

nebula::base::Result<std::string> add(std::string_view payload) {
    const auto comma = payload.find(',');
    if (comma == std::string_view::npos) {
        return nebula::base::Status(nebula::base::StatusCode::kInvalidArgument,
                                    "Add payload must be a,b, for example 7,35");
    }
    try {
        const long long left = std::stoll(std::string(payload.substr(0, comma)));
        const long long right = std::stoll(std::string(payload.substr(comma + 1U)));
        return std::to_string(left + right);
    } catch (const std::exception&) {
        return nebula::base::Status(nebula::base::StatusCode::kInvalidArgument,
                                    "Add payload contains an invalid integer");
    }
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
                                      "NebulaRpcExample");
        server.setThreadCount(2);

        auto status = server.registerMethod(
            "DemoService", "Echo",
            [](std::string_view payload, const nebula::rpc::RpcRequestContext& context)
                -> nebula::base::Result<std::string> {
                std::cout << "Echo request_id=" << context.request_id
                          << " caller=" << context.metadata.caller
                          << " peer=" << context.peer_address << '\n';
                return "echo:" + std::string(payload);
            });
        if (!status.ok()) {
            throw std::runtime_error(status.toString());
        }

        status = server.registerMethod(
            "DemoService", "Upper",
            [](std::string_view payload, const nebula::rpc::RpcRequestContext&)
                -> nebula::base::Result<std::string> {
                std::string output(payload);
                std::transform(output.begin(), output.end(), output.begin(), [](unsigned char ch) {
                    return static_cast<char>(std::toupper(ch));
                });
                return output;
            });
        if (!status.ok()) {
            throw std::runtime_error(status.toString());
        }

        status = server.registerMethod(
            "MathService", "Add",
            [](std::string_view payload, const nebula::rpc::RpcRequestContext&)
                -> nebula::base::Result<std::string> { return add(payload); });
        if (!status.ok()) {
            throw std::runtime_error(status.toString());
        }

        status = server.registerMethod(
            "DemoService", "SlowEcho",
            [](std::string_view payload, const nebula::rpc::RpcRequestContext&)
                -> nebula::base::Result<std::string> {
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                return "slow:" + std::string(payload);
            });
        if (!status.ok()) {
            throw std::runtime_error(status.toString());
        }

        server.start();
        std::cout << "NebulaRPC 示例服务已启动，监听端口 " << port
                  << "，已注册 " << server.methodCount() << " 个方法。" << std::endl;
        std::cout << "按 Ctrl+C 停止。" << std::endl;
        loop.loop();
        global_loop = nullptr;
        return EXIT_SUCCESS;
    } catch (const std::exception& exception) {
        std::cerr << "NebulaRPC 示例服务启动失败: " << exception.what() << '\n';
        return EXIT_FAILURE;
    }
}
