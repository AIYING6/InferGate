#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include "nebula/net/buffer.h"
#include "nebula/net/event_loop.h"
#include "nebula/net/inet_address.h"
#include "nebula/net/tcp_connection.h"
#include "nebula/net/tcp_server.h"

namespace {

nebula::net::EventLoop* global_loop = nullptr;

void signalHandler(int) {
    if (global_loop != nullptr) {
        global_loop->quit();
    }
}

std::uint16_t parsePort(int argc, char* argv[]) {
    if (argc < 2) {
        return 18888;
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

        nebula::net::InetAddress listen_address(port);
        nebula::net::TcpServer server(&loop, listen_address, "NebulaEcho");
        server.setThreadCount(2);

        server.setConnectionCallback([](const nebula::net::TcpConnectionPtr& connection) {
            std::cout << (connection->connected() ? "连接建立: " : "连接关闭: ")
                      << connection->peerAddress().toIpPort() << std::endl;
        });

        server.setMessageCallback(
            [](const nebula::net::TcpConnectionPtr& connection, nebula::net::Buffer* buffer,
               nebula::net::Timestamp) {
                const std::string message = buffer->retrieveAllAsString();
                std::cout << "收到消息: " << message << std::endl;
                connection->send(message);
            });

        server.start();
        std::cout << "Echo Server 已启动，监听端口 " << port << std::endl;
        std::cout << "按 Ctrl+C 停止。" << std::endl;
        loop.loop();
        global_loop = nullptr;
        std::cout << "Echo Server 已停止。" << std::endl;
        return EXIT_SUCCESS;
    } catch (const std::exception& exception) {
        std::cerr << "Echo Server 启动失败: " << exception.what() << std::endl;
        return EXIT_FAILURE;
    }
}
