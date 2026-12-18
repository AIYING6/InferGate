#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "nebula/base/result.h"

namespace infergate::redis {

enum class ReplyType { kSimpleString, kBulkString, kInteger, kNil, kArray };

struct Reply {
    ReplyType type{ReplyType::kNil};
    std::string text;
    std::int64_t integer{0};
    std::vector<Reply> elements;
};

class CommandExecutor {
  public:
    virtual ~CommandExecutor() = default;
    virtual nebula::base::Result<Reply> command(const std::vector<std::string>& args) = 0;
};

struct RedisClientOptions {
    std::string host{"127.0.0.1"};
    std::uint16_t port{6379};
    std::string password;
    int database{0};
    int timeout_ms{500};
};

/**
 * Synchronous RESP client owning one persistent Redis connection.
 *
 * command() is thread-safe, but deliberately blocking. Production request paths
 * should invoke it from a blocking-I/O executor instead of a Reactor/EventLoop
 * thread. The socket is reused across commands and is re-established after a
 * transport/protocol failure on the next command.
 */
class RedisClient final : public CommandExecutor {
  public:
    explicit RedisClient(RedisClientOptions options);
    ~RedisClient() override;

    nebula::base::Result<Reply> command(const std::vector<std::string>& args) override;

  private:
    nebula::base::Result<int> ensureConnectedLocked();
    nebula::base::Result<Reply> commandOnSocket(int fd, const std::vector<std::string>& args);
    void closeLocked() noexcept;

    RedisClientOptions options_;
    std::mutex mutex_;
    int fd_{-1};
};

/**
 * Small pool of persistent RedisClient connections. It remains a synchronous
 * CommandExecutor; callers that run on an EventLoop must offload command() to a
 * blocking worker executor.
 */
class RedisClientPool final : public CommandExecutor {
  public:
    RedisClientPool(RedisClientOptions options, std::size_t connection_count);
    nebula::base::Result<Reply> command(const std::vector<std::string>& args) override;
    [[nodiscard]] std::size_t size() const noexcept { return clients_.size(); }

  private:
    std::vector<std::shared_ptr<RedisClient>> clients_;
    std::atomic_size_t next_index_{0U};
};

std::string encodeRespCommand(const std::vector<std::string>& args);

/**
 * Runs an idempotent Redis command, retrying once when the transport reports
 * an *uncertain* outcome (kUnavailable). Only use this for commands whose
 * replay cannot produce a second side effect (SET/DEL/GET, or a Lua script
 * that is fenced on an attempt id). Non-idempotent commands such as INCR must
 * call executor->command() directly so a lost reply fails closed.
 */
[[nodiscard]] nebula::base::Result<Reply> commandWithRetry(
    const std::shared_ptr<CommandExecutor>& executor,
    const std::vector<std::string>& args);

}  // namespace infergate::redis
