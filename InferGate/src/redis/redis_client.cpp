#include "infergate/redis/redis_client.h"

#include <arpa/inet.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <charconv>
#include <limits>
#include <string>
#include <stdexcept>
#include <utility>

#include "nebula/base/status.h"

namespace infergate::redis {
namespace {
using nebula::base::Result;
using nebula::base::Status;
using nebula::base::StatusCode;

bool sendAll(int fd, std::string_view data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n = ::send(fd, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
        if (n <= 0) return false;
        offset += static_cast<std::size_t>(n);
    }
    return true;
}

class RespSocketReader {
  public:
    explicit RespSocketReader(int fd) : fd_(fd) {}

    Result<char> readChar() {
        if (pos_ == size_) {
            const ssize_t n = ::recv(fd_, buffer_, sizeof(buffer_), 0);
            if (n <= 0) {
                return Status(StatusCode::kUnavailable, "Failed to read from Redis connection");
            }
            pos_ = 0U;
            size_ = static_cast<std::size_t>(n);
        }
        return buffer_[pos_++];
    }

    Result<std::string> readLine() {
        std::string out;
        while (true) {
            auto value = readChar();
            if (!value.ok()) return value.status();
            if (value.value() == '\r') {
                auto lf = readChar();
                if (!lf.ok()) return lf.status();
                if (lf.value() != '\n') {
                    return Status(StatusCode::kProtocolError,
                                  "Invalid Redis RESP line ending");
                }
                return out;
            }
            out.push_back(value.value());
            if (out.size() > 16U * 1024U * 1024U) {
                return Status(StatusCode::kResourceExhausted,
                              "Redis RESP line exceeds limit");
            }
        }
    }

    Result<std::string> readBytes(std::size_t bytes) {
        std::string out;
        out.reserve(bytes);
        while (out.size() < bytes) {
            if (pos_ == size_) {
                const ssize_t n = ::recv(fd_, buffer_, sizeof(buffer_), 0);
                if (n <= 0) {
                    return Status(StatusCode::kUnavailable,
                                  "Failed to read Redis bulk string");
                }
                pos_ = 0U;
                size_ = static_cast<std::size_t>(n);
            }
            const std::size_t take = std::min(bytes - out.size(), size_ - pos_);
            out.append(buffer_ + pos_, take);
            pos_ += take;
        }
        auto cr = readChar();
        auto lf = readChar();
        if (!cr.ok()) return cr.status();
        if (!lf.ok()) return lf.status();
        if (cr.value() != '\r' || lf.value() != '\n') {
            return Status(StatusCode::kProtocolError,
                          "Invalid Redis bulk-string terminator");
        }
        return out;
    }

  private:
    int fd_{-1};
    char buffer_[8192]{};
    std::size_t pos_{0U};
    std::size_t size_{0U};
};

Result<std::int64_t> parseInt(std::string_view text) {
    std::int64_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
        return Status(StatusCode::kProtocolError, "Invalid Redis RESP integer");
    }
    return value;
}

Result<Reply> readReply(RespSocketReader* reader) {
    auto prefix_result = reader->readChar();
    if (!prefix_result.ok()) return prefix_result.status();
    const char prefix = prefix_result.value();
    if (prefix != '+' && prefix != '-' && prefix != ':' &&
        prefix != '$' && prefix != '*') {
        return Status(StatusCode::kProtocolError, "Unknown Redis RESP prefix");
    }

    auto line = reader->readLine();
    if (!line.ok()) return line.status();
    if (prefix == '-') {
        return Status(StatusCode::kUnavailable, "Redis error: " + line.value());
    }
    if (prefix == '+') return Reply{ReplyType::kSimpleString, line.value(), 0, {}};
    if (prefix == ':') {
        auto integer = parseInt(line.value());
        if (!integer.ok()) return integer.status();
        Reply reply;
        reply.type = ReplyType::kInteger;
        reply.integer = integer.value();
        return reply;
    }

    auto length = parseInt(line.value());
    if (!length.ok()) return length.status();
    if (length.value() < 0) return Reply{};
    if (static_cast<std::uint64_t>(length.value()) > 64ULL * 1024ULL * 1024ULL) {
        return Status(StatusCode::kResourceExhausted, "Redis reply exceeds limit");
    }
    if (prefix == '$') {
        auto bytes = reader->readBytes(static_cast<std::size_t>(length.value()));
        if (!bytes.ok()) return bytes.status();
        return Reply{ReplyType::kBulkString, std::move(bytes.value()), 0, {}};
    }

    Reply reply;
    reply.type = ReplyType::kArray;
    reply.elements.reserve(static_cast<std::size_t>(length.value()));
    for (std::int64_t index = 0; index < length.value(); ++index) {
        auto child = readReply(reader);
        if (!child.ok()) return child.status();
        reply.elements.push_back(std::move(child.value()));
    }
    return reply;
}

Result<Reply> readReply(int fd) {
    RespSocketReader reader(fd);
    return readReply(&reader);
}

Result<int> connectSocket(const RedisClientOptions& options) {
    addrinfo hints{}; hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
    addrinfo* result = nullptr;
    const std::string port = std::to_string(options.port);
    const int rc = ::getaddrinfo(options.host.c_str(), port.c_str(), &hints, &result);
    if (rc != 0) return Status(StatusCode::kUnavailable, "Redis DNS resolution failed");
    int fd = -1;
    for (addrinfo* ai = result; ai != nullptr; ai = ai->ai_next) {
        fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        timeval timeout{}; timeout.tv_sec = options.timeout_ms / 1000; timeout.tv_usec = (options.timeout_ms % 1000) * 1000;
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        if (::connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        ::close(fd); fd = -1;
    }
    ::freeaddrinfo(result);
    if (fd < 0) return Status(StatusCode::kUnavailable, "Failed to connect to Redis " + options.host + ":" + std::to_string(options.port));
    return fd;
}
}  // namespace

std::string encodeRespCommand(const std::vector<std::string>& args) {
    std::string out = "*" + std::to_string(args.size()) + "\r\n";
    for (const auto& arg : args) out += "$" + std::to_string(arg.size()) + "\r\n" + arg + "\r\n";
    return out;
}

RedisClient::RedisClient(RedisClientOptions options) : options_(std::move(options)) {
    if (options_.host.empty() || options_.port == 0U || options_.timeout_ms <= 0) {
        throw std::invalid_argument("RedisClient options are invalid");
    }
}

RedisClient::~RedisClient() {
    std::lock_guard<std::mutex> lock(mutex_);
    closeLocked();
}

Result<int> RedisClient::ensureConnectedLocked() {
    if (fd_ >= 0) return fd_;

    auto connected = connectSocket(options_);
    if (!connected.ok()) return connected.status();
    fd_ = connected.value();

    if (!options_.password.empty()) {
        auto auth = commandOnSocket(fd_, {"AUTH", options_.password});
        if (!auth.ok()) {
            const auto status = auth.status();
            closeLocked();
            return status;
        }
    }
    if (options_.database != 0) {
        auto select = commandOnSocket(fd_, {"SELECT", std::to_string(options_.database)});
        if (!select.ok()) {
            const auto status = select.status();
            closeLocked();
            return status;
        }
    }
    return fd_;
}

Result<Reply> RedisClient::command(const std::vector<std::string>& args) {
    if (args.empty()) return Status(StatusCode::kInvalidArgument, "Redis command must not be empty");

    std::lock_guard<std::mutex> lock(mutex_);
    // Bounded reconnect-and-retry loop. The key insight is that a *transport*
    // failure splits into two very different cases:
    //
    //   (a) send() failed / connection was already dead before we wrote the
    //       request: Redis never saw the command, so replaying it is always safe.
    //   (b) send() succeeded but recv() timed out / reset: Redis *may* have
    //       applied the command. Replaying a non-idempotent command (INCR)
    //       would double-count.
    //
    // We retry (a) once on a fresh connection. For (b) we do NOT retry inside
    // the client; instead the caller's Lua scripts are written to be
    // idempotent under replay (attempt_id fencing in kBegin/kComplete/kAbort),
    // so the *upper layer* can safely re-issue after seeing kUnavailable.
    // kMaxConnectAttempts=2 bounds the cost: one reconnect, never a spin.
    constexpr int kMaxConnectAttempts = 2;
    for (int attempt = 0; attempt < kMaxConnectAttempts; ++attempt) {
        auto connected = ensureConnectedLocked();
        if (!connected.ok()) {
            if (attempt + 1 < kMaxConnectAttempts) continue;
            return connected.status();
        }

        const std::string encoded = encodeRespCommand(args);
        if (!sendAll(connected.value(), encoded)) {
            // Case (a): request never left the process. Safe to retry once.
            closeLocked();
            continue;
        }
        auto reply = readReply(connected.value());
        if (!reply.ok()) {
            // Case (b) or a protocol error: outcome uncertain. Drop the
            // connection so the next command starts clean, but surface the
            // error instead of silently replaying a side effect.
            closeLocked();
        }
        return reply;
    }
    return Status(StatusCode::kUnavailable, "Redis command could not be sent after reconnect");
}

Result<Reply> RedisClient::commandOnSocket(int fd, const std::vector<std::string>& args) {
    const std::string encoded = encodeRespCommand(args);
    if (!sendAll(fd, encoded)) return Status(StatusCode::kUnavailable, "Failed to write Redis command");
    return readReply(fd);
}

void RedisClient::closeLocked() noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

RedisClientPool::RedisClientPool(RedisClientOptions options, std::size_t connection_count) {
    if (connection_count == 0U) {
        throw std::invalid_argument("Redis connection pool size must be greater than zero");
    }
    clients_.reserve(connection_count);
    for (std::size_t i = 0; i < connection_count; ++i) {
        clients_.push_back(std::make_shared<RedisClient>(options));
    }
}

Result<Reply> RedisClientPool::command(const std::vector<std::string>& args) {
    const std::size_t index = next_index_.fetch_add(1U, std::memory_order_relaxed);
    return clients_[index % clients_.size()]->command(args);
}

Result<Reply> commandWithRetry(const std::shared_ptr<CommandExecutor>& executor,
                               const std::vector<std::string>& args) {
    // One bounded retry keeps the worst-case latency at two round-trips. Only
    // kUnavailable (uncertain outcome) is retried; protocol and argument
    // errors are deterministic and surface immediately.
    constexpr int kMaxAttempts = 2;
    Result<Reply> reply = Status(StatusCode::kInternal, "unreachable");
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        reply = executor->command(args);
        if (reply.ok()) return reply;
        if (reply.status().code() != StatusCode::kUnavailable) return reply;
    }
    return reply;
}

}  // namespace infergate::redis
