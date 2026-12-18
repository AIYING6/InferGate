#pragma once

#include <chrono>
#include <memory>
#include <string>
#include <string_view>

#include "infergate/redis/redis_client.h"
#include "infergate/security/idempotency_store.h"
#include "nebula/base/result.h"

namespace infergate::redis {

class RedisFixedWindowRateLimiter final {
  public:
    RedisFixedWindowRateLimiter(std::shared_ptr<CommandExecutor> executor,
                                std::string key_prefix, std::size_t limit,
                                std::chrono::milliseconds window);
    nebula::base::Result<bool> allow(std::string_view subject);

  private:
    std::shared_ptr<CommandExecutor> executor_;
    std::string key_prefix_;
    std::size_t limit_;
    std::chrono::milliseconds window_;
};

class RedisIdempotencyStore final {
  public:
    // running_ttl: owner-lease window for a RUNNING record (see
    //   security::IdempotencyStore for the semantic split).
    // done_ttl: replay-cache window for a DONE record.
    RedisIdempotencyStore(std::shared_ptr<CommandExecutor> executor,
                          std::string key_prefix, std::chrono::seconds running_ttl,
                          std::chrono::seconds done_ttl);

    nebula::base::Result<security::IdempotencyDecision> begin(
        std::string_view key, std::string_view fingerprint);
    nebula::base::Status complete(std::string_view key, std::string_view fingerprint,
                                  std::string_view attempt_id,
                                  security::CachedHttpResponse response);
    nebula::base::Status abort(std::string_view key, std::string_view fingerprint,
                               std::string_view attempt_id);

  private:
    std::shared_ptr<CommandExecutor> executor_;
    std::string key_prefix_;
    std::chrono::seconds running_ttl_;
    std::chrono::seconds done_ttl_;
};

}  // namespace infergate::redis
