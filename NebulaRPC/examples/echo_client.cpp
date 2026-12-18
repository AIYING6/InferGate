#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>

namespace {

class FileDescriptor {
  public:
    explicit FileDescriptor(int fd) : fd_(fd) {}
    ~FileDescriptor() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    [[nodiscard]] int get() const noexcept { return fd_; }

  private:
    int fd_;
};

void sendAll(int fd, const std::string& message) {
    std::size_t sent = 0;
    while (sent < message.size()) {
        const ssize_t count = ::send(fd, message.data() + sent, message.size() - sent, MSG_NOSIGNAL);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::system_error(errno, std::generic_category(), "发送失败");
        }
        sent += static_cast<std::size_t>(count);
    }
}

std::string receiveExactly(int fd, std::size_t expected_size) {
    std::string result(expected_size, '\0');
    std::size_t received = 0;
    while (received < expected_size) {
        const ssize_t count = ::recv(fd, result.data() + received, expected_size - received, 0);
        if (count == 0) {
            throw std::runtime_error("服务端在完整回显前关闭了连接");
        }
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::system_error(errno, std::generic_category(), "接收失败");
        }
        received += static_cast<std::size_t>(count);
    }
    return result;
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc < 4) {
        std::cerr << "用法: " << argv[0] << " <服务端IP> <端口> <消息>\n";
        return EXIT_FAILURE;
    }

    try {
        const std::string ip = argv[1];
        const int parsed_port = std::stoi(argv[2]);
        if (parsed_port <= 0 || parsed_port > 65535) {
            throw std::invalid_argument("端口必须在 1 到 65535 之间");
        }
        const auto port = static_cast<std::uint16_t>(parsed_port);
        const std::string message = argv[3];

        const int raw_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
        if (raw_fd < 0) {
            throw std::system_error(errno, std::generic_category(), "创建 Socket 失败");
        }
        FileDescriptor socket_fd(raw_fd);

        sockaddr_in server_address{};
        server_address.sin_family = AF_INET;
        server_address.sin_port = htons(port);
        if (::inet_pton(AF_INET, ip.c_str(), &server_address.sin_addr) != 1) {
            throw std::invalid_argument("无效 IPv4 地址: " + ip);
        }

        if (::connect(socket_fd.get(), reinterpret_cast<sockaddr*>(&server_address),
                      sizeof(server_address)) < 0) {
            throw std::system_error(errno, std::generic_category(), "连接服务端失败");
        }

        sendAll(socket_fd.get(), message);
        const std::string response = receiveExactly(socket_fd.get(), message.size());
        std::cout << "收到服务端回显: " << response << std::endl;
        return response == message ? EXIT_SUCCESS : EXIT_FAILURE;
    } catch (const std::exception& exception) {
        std::cerr << "Echo Client 失败: " << exception.what() << std::endl;
        return EXIT_FAILURE;
    }
}
