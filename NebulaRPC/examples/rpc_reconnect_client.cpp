#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include "nebula/net/event_loop_thread.h"
#include "nebula/net/inet_address.h"
#include "nebula/rpc/rpc_channel.h"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

std::uint16_t parsePort(int argc, char* argv[]) {
    if (argc < 3) {
        return 18897;
    }
    const int port = std::stoi(argv[2]);
    if (port <= 0 || port > 65535) {
        throw std::invalid_argument("端口必须在 1 到 65535 之间");
    }
    return static_cast<std::uint16_t>(port);
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        const std::string ip = argc >= 2 ? argv[1] : "127.0.0.1";
        const std::uint16_t port = parsePort(argc, argv);

        nebula::net::EventLoopThread io_thread({}, "rpc-reconnect-client-io");
        auto* loop = io_thread.startLoop();
        auto channel = nebula::rpc::RpcChannel::create(
            loop, nebula::net::InetAddress(ip, port), "ReconnectChannel");
        channel->setReconnectBackoff(std::chrono::milliseconds(50),
                                     std::chrono::milliseconds(400));
        channel->connect();
        require(channel->waitUntilConnected(std::chrono::seconds(5)),
                "首次连接超时");

        auto first = channel->call("DemoService", "Echo", "before-restart",
                                   std::chrono::seconds(1));
        require(first.ok(), first.status().toString());
        std::cout << "FIRST_CALL_OK" << std::endl;

        require(channel->waitUntilDisconnected(std::chrono::seconds(5)),
                "没有观察到服务端断开");
        std::cout << "DISCONNECTED_OBSERVED" << std::endl;

        require(channel->waitUntilConnected(std::chrono::seconds(8)),
                "服务端恢复后自动重连超时");
        auto second = channel->call("DemoService", "Echo", "after-restart",
                                    std::chrono::seconds(2));
        require(second.ok(), second.status().toString());
        require(second.value().payload == "echo:after-restart",
                "重连后的响应内容错误");
        std::cout << "RECONNECTED_CALL_OK" << std::endl;

        channel->disconnect();
        (void)channel->waitUntilDisconnected(std::chrono::seconds(2));
        channel.reset();
        return EXIT_SUCCESS;
    } catch (const std::exception& exception) {
        std::cerr << "自动重连客户端失败: " << exception.what() << '\n';
        return EXIT_FAILURE;
    }
}
