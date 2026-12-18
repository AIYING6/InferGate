#include <chrono>
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "infergate/redis/redis_lease_store.h"
#include "test_support.h"

namespace {

using infergate::redis::Reply;
using infergate::redis::ReplyType;
using nebula::base::Result;
using nebula::base::Status;
using nebula::base::StatusCode;

// A tiny in-memory stand-in for the subset of Redis the lease store uses.
// It interprets the four Lua scripts by shape (key count + leading command
// words), so the test exercises the real argument layout without a live
// server. Anything unexpected fails the test instead of silently succeeding.
class FakeRedis final : public infergate::redis::CommandExecutor {
  public:
    Result<Reply> command(const std::vector<std::string>& args) override {
        if (args.empty()) {
            return Status(StatusCode::kInvalidArgument, "empty command");
        }
        ++calls;
        if (args[0] == "EVAL") {
            return eval(args);
        }
        if (args[0] == "ZCARD") {
            return integer(static_cast<std::int64_t>(index.size()));
        }
        if (args[0] == "ZRANGE") {
            return zrangeAll();
        }
        if (args[0] == "GET") {
            const auto it = strings.find(args[1]);
            if (it == strings.end()) {
                return nil();
            }
            return text(it->second);
        }
        if (args[0] == "ZREM") {
            const auto erased = index.erase(args[2]);
            return integer(static_cast<std::int64_t>(erased));
        }
        return Status(StatusCode::kInternal, "unexpected command: " + args[0]);
    }

    // Key -> zset member -> score
    std::map<std::string, std::map<std::string, std::int64_t>> zsets;
    std::map<std::string, std::string> strings;
    std::map<std::string, std::int64_t> index;
    int calls{0};

  private:
    static Reply integer(std::int64_t v) {
        Reply r; r.type = ReplyType::kInteger; r.integer = v; return r;
    }
    static Reply text(std::string v) {
        Reply r; r.type = ReplyType::kBulkString; r.text = std::move(v); return r;
    }
    static Reply nil() {
        Reply r; r.type = ReplyType::kNil; return r;
    }

    Reply zrangeAll() {
        Reply r; r.type = ReplyType::kArray;
        for (const auto& [member, score] : index) {
            (void)score;
            r.elements.push_back(text(member));
        }
        return r;
    }

    Result<Reply> eval(const std::vector<std::string>& args) {
        // args = EVAL script numkeys [KEYS...] [ARGV...]
        if (args.size() < 3U) {
            return Status(StatusCode::kInvalidArgument, "malformed EVAL");
        }
        const auto numkeys = static_cast<std::ptrdiff_t>(std::stoull(args[2]));
        std::vector<std::string> keys(args.begin() + 3, args.begin() + 3 + numkeys);
        std::vector<std::string> argv(args.begin() + 3 + numkeys, args.end());
        if (keys.size() == 2U && argv.size() == 4U) {
            // kPutScript: KEYS[1]=lease key, KEYS[2]=index, ARGV=[id, payload,
            //             expires_ms, guard_ttl]
            strings[keys[0]] = argv[1];
            index[argv[0]] = std::stoll(argv[2]);
            return integer(1);
        }
        if (keys.size() == 2U && argv.size() == 3U) {
            // kRenewScript
            if (strings.find(keys[0]) == strings.end()) {
                return integer(0);
            }
            index[argv[0]] = std::stoll(argv[1]);
            return integer(1);
        }
        if (keys.size() == 2U && argv.size() == 1U) {
            // kRemoveScript
            const auto it = strings.find(keys[0]);
            if (it == strings.end()) {
                return nil();
            }
            Reply payload = text(it->second);
            strings.erase(it);
            index.erase(argv[0]);
            return payload;
        }
        if (keys.size() == 1U && argv.size() == 2U) {
            // kReapScript: KEYS[1]=index, ARGV=[now_ms, prefix]
            const auto now_ms = std::stoll(argv[0]);
            Reply r; r.type = ReplyType::kArray;
            std::vector<std::string> expired;
            for (const auto& [id, score] : index) {
                if (score <= now_ms) expired.push_back(id);
            }
            for (const auto& id : expired) {
                const std::string key = argv[1] + ":lease:" + id;
                const auto it = strings.find(key);
                if (it != strings.end()) {
                    // Mirror the real script: payload is backend|model|request_id,
                    // split on the first two separators, request_id takes the rest.
                    const auto sep1 = it->second.find('|');
                    const auto sep2 = it->second.find('|', sep1 == std::string::npos ? 0U : sep1 + 1U);
                    r.elements.push_back(text(id));
                    r.elements.push_back(text(it->second.substr(0U, sep1)));
                    r.elements.push_back(text(sep1 == std::string::npos || sep2 == std::string::npos
                                                 ? std::string{}
                                                 : it->second.substr(sep1 + 1U, sep2 - sep1 - 1U)));
                    r.elements.push_back(text(sep2 == std::string::npos ? std::string{}
                                                                        : it->second.substr(sep2 + 1U)));
                    strings.erase(it);
                }
                index.erase(id);
            }
            return r;
        }
        return Status(StatusCode::kInvalidArgument, "unrecognised script shape");
    }
};

infergate::scheduler::LeaseRecord makeRecord(std::string backend,
                                             std::chrono::milliseconds ttl) {
    infergate::scheduler::LeaseRecord record;
    record.backend_id = std::move(backend);
    record.model = "demo-model";
    record.request_id = "req-1";
    record.expires_at = std::chrono::system_clock::now() + ttl;
    return record;
}

}  // namespace

int main() {
    using infergate::redis::RedisLeaseStore;

    // ---- put + restore round-trip --------------------------------------
    auto redis = std::make_shared<FakeRedis>();
    RedisLeaseStore store(redis, "ig");
    INFERGATE_CHECK(store.put("lease_a", makeRecord("backend-1", std::chrono::seconds(30))).ok());
    INFERGATE_CHECK(store.put("lease_b", makeRecord("backend-1", std::chrono::seconds(30))).ok());
    INFERGATE_CHECK(store.put("lease_c", makeRecord("backend-2", std::chrono::seconds(30))).ok());
    INFERGATE_CHECK(store.size() == 3U);

    auto restored = store.restore();
    INFERGATE_CHECK(restored.ok());
    INFERGATE_CHECK(restored.value().at("backend-1") == 2U);
    INFERGATE_CHECK(restored.value().at("backend-2") == 1U);

    // ---- remove returns the attribution record --------------------------
    auto removed = store.remove("lease_b");
    INFERGATE_CHECK(removed.ok());
    INFERGATE_CHECK(removed.value().backend_id == "backend-1");
    INFERGATE_CHECK(removed.value().model == "demo-model");
    INFERGATE_CHECK(store.size() == 2U);

    // Removing again is kNotFound, never a second copy of the record.
    INFERGATE_CHECK(store.remove("lease_b").status().code() == StatusCode::kNotFound);

    // ---- renew is conditional ------------------------------------------
    INFERGATE_CHECK(store.renew("lease_a", std::chrono::milliseconds(60000)).ok());
    INFERGATE_CHECK(store.renew("missing", std::chrono::milliseconds(60000)).code() ==
                    StatusCode::kNotFound);

    // ---- reap only touches expired leases and reports full attribution --
    INFERGATE_CHECK(store.put("lease_old", makeRecord("backend-2", std::chrono::seconds(-1))).ok());
    INFERGATE_CHECK(store.size() == 3U);
    const auto expired = store.reapExpired();
    INFERGATE_CHECK(expired.size() == 1U);
    INFERGATE_CHECK(expired[0].backend_id == "backend-2");
    INFERGATE_CHECK(expired[0].model == "demo-model");
    INFERGATE_CHECK(expired[0].request_id == "req-1");
    INFERGATE_CHECK(store.size() == 2U);

    // ---- transport failure surfaces as kUnavailable (caller fails closed)
    class DownExecutor final : public infergate::redis::CommandExecutor {
      public:
        Result<Reply> command(const std::vector<std::string>&) override {
            return Status(StatusCode::kUnavailable, "connection refused");
        }
    };
    RedisLeaseStore down(std::make_shared<DownExecutor>(), "ig");
    INFERGATE_CHECK(down.put("lease_x", makeRecord("b", std::chrono::seconds(10)))
                        .status().code() == StatusCode::kUnavailable);
    INFERGATE_CHECK(down.reapExpired().empty());

    std::cout << "redis_lease_store_test passed\n";
    return EXIT_SUCCESS;
}
