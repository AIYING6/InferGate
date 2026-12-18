#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

#include "infergate/redis/redis_client.h"

namespace {

bool sendAll(int fd, std::string_view data) {
    std::size_t offset = 0U;
    while (offset < data.size()) {
        const ssize_t n = ::send(fd, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
        if (n <= 0) return false;
        offset += static_cast<std::size_t>(n);
    }
    return true;
}

}  // namespace

int main() {
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) return EXIT_FAILURE;

    int reuse = 1;
    (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(listen_fd, 4) != 0) {
        ::close(listen_fd);
        return EXIT_FAILURE;
    }

    socklen_t address_len = sizeof(address);
    if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&address), &address_len) != 0) {
        ::close(listen_fd);
        return EXIT_FAILURE;
    }
    const std::uint16_t port = ntohs(address.sin_port);

    std::atomic_int accepted{0};
    std::atomic_int commands{0};
    std::thread server([&] {
        const int fd = ::accept(listen_fd, nullptr, nullptr);
        if (fd < 0) return;
        accepted.fetch_add(1);

        timeval timeout{};
        timeout.tv_sec = 2;
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

        std::string buffered;
        char data[256];
        while (commands.load() < 2) {
            const ssize_t n = ::recv(fd, data, sizeof(data), 0);
            if (n <= 0) break;
            buffered.append(data, static_cast<std::size_t>(n));
            constexpr std::string_view kPing = "$4\r\nPING\r\n";
            for (;;) {
                const auto pos = buffered.find(kPing);
                if (pos == std::string::npos) break;
                buffered.erase(0, pos + kPing.size());
                if (!sendAll(fd, "+PONG\r\n")) break;
                commands.fetch_add(1);
            }
        }
        ::close(fd);
    });

    infergate::redis::RedisClientOptions options;
    options.host = "127.0.0.1";
    options.port = port;
    options.timeout_ms = 500;
    {
        infergate::redis::RedisClient client(options);
        auto first = client.command({"PING"});
        auto second = client.command({"PING"});
        if (!first.ok() || !second.ok() ||
            first.value().type != infergate::redis::ReplyType::kSimpleString ||
            second.value().type != infergate::redis::ReplyType::kSimpleString ||
            first.value().text != "PONG" || second.value().text != "PONG") {
            ::shutdown(listen_fd, SHUT_RDWR);
            server.join();
            ::close(listen_fd);
            return EXIT_FAILURE;
        }
    }

    server.join();
    ::close(listen_fd);
    if (accepted.load() != 1 || commands.load() != 2) {
        std::cerr << "RedisClient did not reuse one TCP connection\n";
        return EXIT_FAILURE;
    }
    std::cout << "REDIS_PERSISTENT_CONNECTION_OK\n";
    return EXIT_SUCCESS;
}
