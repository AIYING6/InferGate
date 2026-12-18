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
#include "nebula/rpc/rpc_codec.h"
#include "nebula/rpc/wire_protocol.h"

namespace {

nebula::net::EventLoop* global_loop = nullptr;

void signalHandler(int) {
    if (global_loop != nullptr) {
        global_loop->quit();
    }
}

std::uint16_t parsePort(int argc, char* argv[]) {
    if (argc < 2) {
        return 18890;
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
        nebula::net::TcpServer server(&loop, listen_address, "NebulaRpcFrameEcho");
        server.setThreadCount(2);

        const auto codec = std::make_shared<nebula::rpc::RpcCodec>();
        server.setMessageCallback(
            [codec](const nebula::net::TcpConnectionPtr& connection,
                    nebula::net::Buffer* buffer, nebula::net::Timestamp) {
                while (true) {
                    auto decoded = codec->tryDecode(buffer);
                    if (!decoded.ok()) {
                        std::cerr << "协议错误，关闭连接: " << decoded.status().toString() << '\n';
                        connection->forceClose();
                        return;
                    }
                    if (decoded.value().state == nebula::rpc::DecodeState::kNeedMoreData) {
                        return;
                    }

                    const auto& request = *decoded.value().frame;
                    if (request.frame_type != nebula::rpc::FrameType::kRequest) {
                        std::cerr << "演示服务只接收 REQUEST，实际收到: "
                                  << nebula::rpc::frameTypeName(request.frame_type) << '\n';
                        connection->forceClose();
                        return;
                    }

                    nebula::rpc::RpcFrame response;
                    response.frame_type = nebula::rpc::FrameType::kResponse;
                    response.request_id = request.request_id;
                    response.metadata = request.metadata;
                    response.payload = "echo:" + request.payload;

                    auto encoded = codec->encode(response);
                    if (!encoded.ok()) {
                        std::cerr << "响应编码失败: " << encoded.status().toString() << '\n';
                        connection->forceClose();
                        return;
                    }
                    connection->send(encoded.value());
                }
            });

        server.start();
        std::cout << "RPC Frame Echo Server 已启动，监听端口 " << port << std::endl;
        std::cout << "按 Ctrl+C 停止。" << std::endl;
        loop.loop();
        global_loop = nullptr;
        return EXIT_SUCCESS;
    } catch (const std::exception& exception) {
        std::cerr << "RPC Frame Echo Server 启动失败: " << exception.what() << '\n';
        return EXIT_FAILURE;
    }
}
