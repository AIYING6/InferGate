#include "infergate/redis/redis_lease_store.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "nebula/base/status.h"

namespace infergate::redis {
namespace {

using nebula::base::Result;
using nebula::base::Status;
using nebula::base::StatusCode;
using scheduler::LeaseRecord;

// Lease payload is a compact "backend|model|request_id" triple. Expiry lives
// only in the zset score so renew never has to rewrite the payload.
constexpr char kFieldSeparator = '|';

// Guard TTL on the lease key. Reaping is scheduler-driven; this TTL only
// cleans up debris after a long scheduler outage and must be comfortably
// larger than any lease_ttl so it never fires on the normal path.
constexpr std::int64_t kGuardTtlMultiplier = 10LL;

std::int64_t nowMillis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::int64_t expiresAtMillis(const LeaseRecord& record) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               record.expires_at.time_since_epoch())
        .count();
}

std::string encodePayload(const LeaseRecord& record) {
    return record.backend_id + kFieldSeparator + record.model + kFieldSeparator +
           record.request_id;
}

Result<LeaseRecord> decodePayload(const std::string& payload,
                                  std::int64_t expires_at_ms) {
    const auto first = payload.find(kFieldSeparator);
    if (first == std::string::npos) {
        return Status(StatusCode::kInternal, "Corrupt lease payload: " + payload);
    }
    const auto second = payload.find(kFieldSeparator, first + 1U);
    if (second == std::string::npos) {
        return Status(StatusCode::kInternal, "Corrupt lease payload: " + payload);
    }
    LeaseRecord record;
    record.backend_id = payload.substr(0U, first);
    record.model = payload.substr(first + 1U, second - first - 1U);
    record.request_id = payload.substr(second + 1U);
    record.expires_at = std::chrono::system_clock::time_point(
        std::chrono::milliseconds(expires_at_ms));
    return record;
}

// KEYS[1] = lease key, KEYS[2] = zset index
// ARGV[1] = lease_id, ARGV[2] = payload, ARGV[3] = expires_at_ms,
// ARGV[4] = guard_ttl_ms
// Idempotent: SET + ZADD both overwrite. Replay after a lost reply is a no-op.
constexpr std::string_view kPutScript = R"lua(
redis.call('SET', KEYS[1], ARGV[2], 'PX', ARGV[4])
redis.call('ZADD', KEYS[2], ARGV[3], ARGV[1])
return 1
)lua";

// KEYS[1] = lease key, KEYS[2] = zset index
// ARGV[1] = lease_id, ARGV[2] = new_expires_at_ms, ARGV[3] = guard_ttl_ms
// Conditional on the lease still existing, so a replay is a no-op.
constexpr std::string_view kRenewScript = R"lua(
if redis.call('EXISTS', KEYS[1]) == 0 then
  return 0
end
redis.call('ZADD', KEYS[2], ARGV[2], ARGV[1])
redis.call('PEXPIRE', KEYS[1], ARGV[3])
return 1
)lua";

// KEYS[1] = lease key, KEYS[2] = zset index
// ARGV[1] = lease_id
// Atomic get-and-delete: the returned payload and the removed entry are
// guaranteed to be the same version. Replay after a lost reply returns nil
// (surfaced as kNotFound), never a second copy of the record.
constexpr std::string_view kRemoveScript = R"lua(
local payload = redis.call('GET', KEYS[1])
if payload then
  redis.call('DEL', KEYS[1])
  redis.call('ZREM', KEYS[2], ARGV[1])
end
return payload
)lua";

// KEYS[1] = zset index, ARGV[1] = now_ms, ARGV[2] = key prefix for lease keys
// Returns a flat array {lease_id, backend_id, model, request_id, ...} so the
// caller can attribute the reaped lease and drop per-request side state (such
// as a pending prefix-cache block chain).
// ZRANGEBYSCORE + loop + DEL/ZREM happen atomically so two scheduler
// instances cannot reap the same lease twice.
constexpr std::string_view kReapScript = R"lua(
local expired = redis.call('ZRANGEBYSCORE', KEYS[1], '-inf', ARGV[1])
local result = {}
for _, lease_id in ipairs(expired) do
  local lease_key = ARGV[2] .. ':lease:' .. lease_id
  local payload = redis.call('GET', lease_key)
  if payload then
    local backend, model, request_id = string.match(payload, '^([^|]*)|([^|]*)|(.*)$')
    table.insert(result, lease_id)
    table.insert(result, backend or '')
    table.insert(result, model or '')
    table.insert(result, request_id or '')
  end
  redis.call('DEL', lease_key)
  redis.call('ZREM', KEYS[1], lease_id)
end
return result
)lua";

}  // namespace

RedisLeaseStore::RedisLeaseStore(std::shared_ptr<CommandExecutor> executor,
                                 std::string key_prefix)
    : executor_(std::move(executor)), key_prefix_(std::move(key_prefix)) {
    if (!executor_ || key_prefix_.empty()) {
        throw std::invalid_argument("RedisLeaseStore requires an executor and a key prefix");
    }
}

std::string RedisLeaseStore::leaseKey(std::string_view lease_id) const {
    return key_prefix_ + ":lease:" + std::string(lease_id);
}

std::string RedisLeaseStore::indexKey() const {
    return key_prefix_ + ":leases";
}

Result<std::size_t> RedisLeaseStore::put(const std::string& lease_id,
                                         LeaseRecord record) {
    const std::int64_t expires_ms = expiresAtMillis(record);
    const std::int64_t guard_ttl_ms = std::max<std::int64_t>(
        1LL, (expires_ms - nowMillis()) * kGuardTtlMultiplier);
    auto reply = commandWithRetry(
        executor_,
        {"EVAL", std::string(kPutScript), "2", leaseKey(lease_id), indexKey(),
         lease_id, encodePayload(record), std::to_string(expires_ms),
         std::to_string(guard_ttl_ms)});
    if (!reply.ok()) {
        return reply.status();
    }
    // The registry's own counter is the source of truth for capacity; the
    // store only has to persist the record, so report a placeholder count.
    return std::size_t{0U};
}

Status RedisLeaseStore::renew(std::string_view lease_id,
                              std::chrono::milliseconds ttl) {
    const std::int64_t expires_ms = nowMillis() + ttl.count();
    const std::int64_t guard_ttl_ms =
        std::max<std::int64_t>(1LL, ttl.count() * kGuardTtlMultiplier);
    auto reply = commandWithRetry(
        executor_,
        {"EVAL", std::string(kRenewScript), "2", leaseKey(lease_id), indexKey(),
         std::string(lease_id), std::to_string(expires_ms),
         std::to_string(guard_ttl_ms)});
    if (!reply.ok()) {
        return reply.status();
    }
    if (reply.value().type != ReplyType::kInteger || reply.value().integer != 1LL) {
        return {StatusCode::kNotFound,
                "Lease does not exist or has expired: " + std::string(lease_id)};
    }
    return Status::okStatus();
}

Result<LeaseRecord> RedisLeaseStore::remove(std::string_view lease_id) {
    auto reply = commandWithRetry(
        executor_,
        {"EVAL", std::string(kRemoveScript), "2", leaseKey(lease_id), indexKey(),
         std::string(lease_id)});
    if (!reply.ok()) {
        return reply.status();
    }
    if (reply.value().type != ReplyType::kBulkString) {
        return Status(StatusCode::kNotFound,
                      "Lease does not exist or has expired: " + std::string(lease_id));
    }
    // Expiry lives in the zset score, not the payload; the caller only needs
    // the backend attribution, so decode with a zero placeholder timestamp.
    return decodePayload(reply.value().text, 0);
}

std::vector<LeaseRecord> RedisLeaseStore::reapExpired() {
    auto reply = commandWithRetry(
        executor_, {"EVAL", std::string(kReapScript), "1", indexKey(),
                    std::to_string(nowMillis()), key_prefix_});
    if (!reply.ok()) {
        return {};
    }
    std::vector<LeaseRecord> expired;
    const auto& elements = reply.value().elements;
    for (std::size_t i = 0U; i + 3U < elements.size(); i += 4U) {
        LeaseRecord record;
        record.backend_id = elements[i + 1U].text;
        record.model = elements[i + 2U].text;
        record.request_id = elements[i + 3U].text;
        expired.push_back(std::move(record));
    }
    return expired;
}

std::size_t RedisLeaseStore::size() const {
    auto reply = executor_->command({"ZCARD", indexKey()});
    if (!reply.ok() || reply.value().type != ReplyType::kInteger) {
        return 0U;
    }
    return static_cast<std::size_t>(reply.value().integer);
}

Result<std::unordered_map<std::string, std::size_t>> RedisLeaseStore::restore() {
    // The zset is bounded by the live lease count, so one ZRANGE 0 -1 is
    // cheaper and more deterministic than a SCAN loop over key space.
    auto index = commandWithRetry(executor_, {"ZRANGE", indexKey(), "0", "-1"});
    if (!index.ok()) {
        return index.status();
    }
    std::unordered_map<std::string, std::size_t> counts;
    for (const auto& element : index.value().elements) {
        const std::string& id = element.text;
        auto detail = commandWithRetry(executor_, {"GET", leaseKey(id)});
        if (!detail.ok()) {
            return detail.status();
        }
        if (detail.value().type != ReplyType::kBulkString) {
            // Index member whose payload was already reaped by the guard TTL.
            // Drop the orphan so it cannot inflate a later restore.
            (void)commandWithRetry(executor_, {"ZREM", indexKey(), id});
            continue;
        }
        auto record = decodePayload(detail.value().text, 0);
        if (!record.ok()) {
            return record.status();
        }
        ++counts[record.value().backend_id];
    }
    return counts;
}

}  // namespace infergate::redis
