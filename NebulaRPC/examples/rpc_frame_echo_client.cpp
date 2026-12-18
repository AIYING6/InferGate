#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "nebula/net/buffer.h"
#include "nebula/rpc/rpc_codec.h"
#include "nebula/rpc/wire_protocol.h"

namespace {

class SocketGuard {
  public:
    explicit SocketGuard(int fd) : fd_(fd) {}
    ~SocketGuard() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    SocketGuard(const SocketGuard&) = delete;
    SocketGuard& operator=(const SocketGuard&) = delete;

  private:
    int fd_;
};

std::uint16_t parsePort(int argc, char* argv[]) {
    if (argc < 3) {
        return 18890;
    }
    const int port = std::stoi(argv[2]);
    if (port <= 0 || port > 65535) {
        throw std::invalid_argument("端口必须在 1 到 65535 之间");
    }
    return static_cast<std::uint16_t>(port);
}

void sendAll(int socket_fd, const char* data, std::size_t length) {
    std::size_t sent = 0;
    while (sent < length) {
        const ssize_t result = ::send(socket_fd, data + sent, length - sent, MSG_NOSIGNAL);
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error("send 失败: " + std::string(std::strerror(errno)));
        }
        if (result == 0) {
            throw std::runtime_error("send 返回 0，连接无法继续发送");
        }
        sent += static_cast<std::size_t>(result);
    }
}

nebula::rpc::RpcFrame makeRequest(std::uint64_t request_id, std::string payload) {
    nebula::rpc::RpcFrame frame;
    frame.frame_type = nebula::rpc::FrameType::kRequest;
    frame.request_id = request_id;
    frame.metadata = "service=FrameEcho;method=Echo";
    frame.payload = std::move(payload);
    return frame;
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        const std::string host = argc >= 2 ? argv[1] : "127.0.0.1";
        const std::uint16_t port = parsePort(argc, argv);

        const int socket_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
        if (socket_fd < 0) {
            throw std::runtime_error("socket 失败: " + std::string(std::strerror(errno)));
        }
        SocketGuard socket_guard(socket_fd);

        sockaddr_in server_address{};
        server_address.sin_family = AF_INET;
        server_address.sin_port = htons(port);
        if (::inet_pton(AF_INET, host.c_str(), &server_address.sin_addr) != 1) {
            throw std::invalid_argument("只支持 IPv4 地址，例如 127.0.0.1");
        }
        if (::connect(socket_fd, reinterpret_cast<sockaddr*>(&server_address),
                      sizeof(server_address)) < 0) {
            throw std::runtime_error("connect 失败: " + std::string(std::strerror(errno)));
        }

        nebula::rpc::RpcCodec codec;
        const std::array requests{
            makeRequest(1, "first"),
            makeRequest(2, "second"),
            makeRequest(3, "third"),
        };

        std::vector<std::string> encoded_requests;
        for (const auto& request : requests) {
            auto encoded = codec.encode(request);
            if (!encoded.ok()) {
                throw std::runtime_error("编码请求失败: " + encoded.status().toString());
            }
            encoded_requests.push_back(encoded.value());
        }

        const std::string sticky = encoded_requests[0] + encoded_requests[1];
        sendAll(socket_fd, sticky.data(), sticky.size());

        const std::size_t split = encoded_requests[2].size() / 2;
        sendAll(socket_fd, encoded_requests[2].data(), split);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        sendAll(socket_fd, encoded_requests[2].data() + split,
                encoded_requests[2].size() - split);

        nebula::net::Buffer input;
        std::size_t response_count = 0;
        while (response_count < requests.size()) {
            char receive_buffer[4096];
            const ssize_t received = ::recv(socket_fd, receive_buffer, sizeof(receive_buffer), 0);
            if (received < 0) {
                if (errno == EINTR) {
                    continue;
                }
                throw std::runtime_error("recv 失败: " + std::string(std::strerror(errno)));
            }
            if (received == 0) {
                throw std::runtime_error("服务端在所有响应到达前关闭连接");
            }
            input.append(receive_buffer, static_cast<std::size_t>(received));

            while (true) {
                auto decoded = codec.tryDecode(&input);
                if (!decoded.ok()) {
                    throw std::runtime_error("响应解码失败: " + decoded.status().toString());
                }
                if (decoded.value().state == nebula::rpc::DecodeState::kNeedMoreData) {
                    break;
                }

                const auto& response = *decoded.value().frame;
                if (response.frame_type != nebula::rpc::FrameType::kResponse) {
                    throw std::runtime_error("收到的不是 RESPONSE");
                }
                const std::string expected = "echo:" + requests[response_count].payload;
                if (response.request_id != requests[response_count].request_id ||
                    response.payload != expected) {
                    throw std::runtime_error("响应 request_id 或 payload 不匹配");
                }

                std::cout << "收到响应 request_id=" << response.request_id
                          << " payload=" << response.payload << '\n';
                ++response_count;
            }
        }

        std::cout << "RPC Frame TCP 集成演示成功，共收到 " << response_count << " 条响应。\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& exception) {
        std::cerr << "RPC Frame Echo Client 失败: " << exception.what() << '\n';
        return EXIT_FAILURE;
    }
}
