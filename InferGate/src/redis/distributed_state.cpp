#include "infergate/redis/distributed_state.h"

#include <charconv>
#include <cstdint>

#include "nebula/base/status.h"

namespace infergate::redis {
namespace {
using nebula::base::Result;
using nebula::base::Status;
using nebula::base::StatusCode;

constexpr std::string_view kRateLimitScript = R"lua(
local current = redis.call('INCR', KEYS[1])
if current == 1 then redis.call('PEXPIRE', KEYS[1], ARGV[1]) end
return current
)lua";

constexpr std::string_view kBeginScript = R"lua(
local fp = redis.call('HGET', KEYS[1], 'fingerprint')
if not fp then
  local attempt = tostring(redis.call('INCR', KEYS[2]))
  redis.call('HSET', KEYS[1], 'fingerprint', ARGV[1], 'state', 'RUNNING', 'attempt_id', attempt)
  -- ARGV[2] is the RUNNING owner-lease TTL. Keep it short: a crashed owner must
  -- not block same-key retries for the whole replay-cache window.
  redis.call('PEXPIRE', KEYS[1], ARGV[2])
  return {'STARTED', attempt}
end
if fp ~= ARGV[1] then return {'CONFLICT'} end
local state = redis.call('HGET', KEYS[1], 'state')
if state == 'RUNNING' then return {'IN_PROGRESS'} end
-- DONE entries are cache records and may use sliding retention (ARGV[3], the
-- replay TTL). RUNNING TTL is an owner lease and is intentionally not refreshed
-- by observer retries.
redis.call('PEXPIRE', KEYS[1], ARGV[3])
return {'REPLAY', redis.call('HGET', KEYS[1], 'status'), redis.call('HGET', KEYS[1], 'body')}
)lua";

constexpr std::string_view kCompleteScript = R"lua(
if redis.call('HGET', KEYS[1], 'fingerprint') ~= ARGV[1] then return 0 end
if redis.call('HGET', KEYS[1], 'attempt_id') ~= ARGV[2] then return 0 end
if redis.call('HGET', KEYS[1], 'state') ~= 'RUNNING' then return 0 end
redis.call('HSET', KEYS[1], 'state', 'DONE', 'status', ARGV[3], 'body', ARGV[4])
redis.call('PEXPIRE', KEYS[1], ARGV[5])
return 1
)lua";

constexpr std::string_view kAbortScript = R"lua(
local fingerprint = redis.call('HGET', KEYS[1], 'fingerprint')
local attempt_id = redis.call('HGET', KEYS[1], 'attempt_id')
local state = redis.call('HGET', KEYS[1], 'state')
if fingerprint == ARGV[1] and attempt_id == ARGV[2] and state == 'RUNNING' then
  return redis.call('DEL', KEYS[1])
end
return 0
)lua";

Result<std::int64_t> asInteger(const Reply& reply) {
    if (reply.type != ReplyType::kInteger) return Status(StatusCode::kProtocolError, "Redis Lua script must return an integer");
    return reply.integer;
}

Result<std::string> asText(const Reply& reply) {
    if (reply.type != ReplyType::kBulkString && reply.type != ReplyType::kSimpleString) {
        return Status(StatusCode::kProtocolError, "Redis Lua script must return a string");
    }
    return reply.text;
}

Result<int> parseStatusCode(std::string_view text) {
    int value = 0; const auto [ptr, ec] = std::from_chars(text.data(), text.data()+text.size(), value);
    if (ec != std::errc{} || ptr != text.data()+text.size()) return Status(StatusCode::kProtocolError, "Redis idempotency cache status is not an integer");
    return value;
}
}  // namespace

RedisFixedWindowRateLimiter::RedisFixedWindowRateLimiter(std::shared_ptr<CommandExecutor> executor,
                                                         std::string key_prefix, std::size_t limit,
                                                         std::chrono::milliseconds window)
    : executor_(std::move(executor)), key_prefix_(std::move(key_prefix)), limit_(limit), window_(window) {
    if (!executor_ || limit_ == 0U || window_ <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("Invalid RedisFixedWindowRateLimiter arguments");
    }
}

Result<bool> RedisFixedWindowRateLimiter::allow(std::string_view subject) {
    const std::string key = key_prefix_ + ":rate:" + std::string(subject);
    // Deliberately NOT retried: the script is INCR-based (non-idempotent). A
    // lost reply after INCR leaves the window count already advanced; the
    // caller treats kUnavailable as fail-closed (reject the request), which is
    // the safe direction for a rate limiter.
    auto reply = executor_->command({"EVAL", std::string(kRateLimitScript), "1", key,
                                     std::to_string(window_.count())});
    if (!reply.ok()) return reply.status();
    auto count = asInteger(reply.value());
    if (!count.ok()) return count.status();
    return count.value() <= static_cast<std::int64_t>(limit_);
}

namespace {

// All three idempotency Lua scripts are replay-safe by construction:
//   kBeginScript    fences on attempt_id; a replay of the same fingerprint
//                   after a lost reply returns IN_PROGRESS, never a second STARTED.
//   kCompleteScript / kAbortScript match fingerprint+attempt_id+state==RUNNING;
//                   a replay is a no-op returning 0 (surfaced as kNotFound).
// So when the transport reports an *uncertain* outcome (kUnavailable), the
// caller may re-issue the EVAL once on a fresh connection without risking a
// double side effect. The retry itself lives in redis::commandWithRetry.

}  // namespace

RedisIdempotencyStore::RedisIdempotencyStore(std::shared_ptr<CommandExecutor> executor,
                                             std::string key_prefix,
                                             std::chrono::seconds running_ttl,
                                             std::chrono::seconds done_ttl)
    : executor_(std::move(executor)), key_prefix_(std::move(key_prefix)),
      running_ttl_(running_ttl), done_ttl_(done_ttl) {
    if (!executor_ || running_ttl_ <= std::chrono::seconds::zero() ||
        done_ttl_ <= std::chrono::seconds::zero()) {
        throw std::invalid_argument("Invalid RedisIdempotencyStore arguments");
    }
}

Result<security::IdempotencyDecision> RedisIdempotencyStore::begin(std::string_view key, std::string_view fingerprint) {
    const auto running_ms = std::to_string(
        std::chrono::duration_cast<std::chrono::milliseconds>(running_ttl_).count());
    const auto done_ms = std::to_string(
        std::chrono::duration_cast<std::chrono::milliseconds>(done_ttl_).count());
    auto reply = commandWithRetry(executor_, {"EVAL", std::string(kBeginScript), "2",
                                           key_prefix_ + ":idem:" + std::string(key),
                                           key_prefix_ + ":idem:attempt_seq",
                                           std::string(fingerprint), running_ms, done_ms});
    if (!reply.ok()) return reply.status();
    if (reply.value().type != ReplyType::kArray || reply.value().elements.empty()) {
        return Status(StatusCode::kProtocolError,
                      "Invalid Redis idempotency begin response");
    }
    auto tag = asText(reply.value().elements[0]); if (!tag.ok()) return tag.status();
    if (tag.value() == "STARTED" && reply.value().elements.size() == 2U) {
        auto attempt = asText(reply.value().elements[1]); if (!attempt.ok()) return attempt.status();
        return security::IdempotencyDecision{security::IdempotencyDecisionKind::kStarted, std::nullopt, attempt.value()};
    }
    if (tag.value() == "CONFLICT") return security::IdempotencyDecision{security::IdempotencyDecisionKind::kConflict, std::nullopt, {}};
    if (tag.value() == "IN_PROGRESS") return security::IdempotencyDecision{security::IdempotencyDecisionKind::kInProgress, std::nullopt, {}};
    if (tag.value() == "REPLAY" && reply.value().elements.size() == 3U) {
        auto status_text = asText(reply.value().elements[1]); if (!status_text.ok()) return status_text.status();
        auto status = parseStatusCode(status_text.value()); if (!status.ok()) return status.status();
        auto body = asText(reply.value().elements[2]); if (!body.ok()) return body.status();
        security::CachedHttpResponse response{status.value(), body.value()};
        return security::IdempotencyDecision{security::IdempotencyDecisionKind::kReplay, std::move(response), {}};
    }
    return Status(StatusCode::kProtocolError, "Redis idempotency begin returned an unknown state");
}

Status RedisIdempotencyStore::complete(std::string_view key, std::string_view fingerprint,
                                       std::string_view attempt_id,
                                       security::CachedHttpResponse response) {
    auto reply = commandWithRetry(executor_, {"EVAL", std::string(kCompleteScript), "1",
                                           key_prefix_ + ":idem:" + std::string(key), std::string(fingerprint),
                                           std::string(attempt_id), std::to_string(response.status_code), std::move(response.body),
                                           std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(done_ttl_).count())});
    if (!reply.ok()) return reply.status();
    auto value = asInteger(reply.value()); if (!value.ok()) return value.status();
    if (value.value() == 0) {
        return Status(StatusCode::kNotFound,
                      "Redis idempotency completion rejected a stale/non-owner attempt");
    }
    return Status::okStatus();
}

Status RedisIdempotencyStore::abort(std::string_view key, std::string_view fingerprint,
                                    std::string_view attempt_id) {
    auto reply = commandWithRetry(executor_, {"EVAL", std::string(kAbortScript), "1",
                                           key_prefix_ + ":idem:" + std::string(key), std::string(fingerprint),
                                           std::string(attempt_id)});
    if (!reply.ok()) return reply.status();
    auto value = asInteger(reply.value()); if (!value.ok()) return value.status();
    if (value.value() == 0) {
        return Status(StatusCode::kNotFound,
                      "Redis idempotency abort rejected a stale/non-owner attempt");
    }
    return Status::okStatus();
}

}  // namespace infergate::redis
