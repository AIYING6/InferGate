#include <cstdlib>
#include <deque>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "infergate/redis/distributed_state.h"

namespace {
class FakeExecutor final : public infergate::redis::CommandExecutor {
  public:
    nebula::base::Result<infergate::redis::Reply> command(const std::vector<std::string>& args) override {
        commands.push_back(args);
        if (replies.empty()) {
            return nebula::base::Status(nebula::base::StatusCode::kInternal, "fake reply exhausted");
        }
        auto reply = std::move(replies.front());
        replies.pop_front();
        return reply;
    }
    std::deque<infergate::redis::Reply> replies;
    std::vector<std::vector<std::string>> commands;
};

infergate::redis::Reply integer(std::int64_t value) {
    infergate::redis::Reply reply; reply.type = infergate::redis::ReplyType::kInteger; reply.integer = value; return reply;
}
infergate::redis::Reply text(std::string value) {
    infergate::redis::Reply reply; reply.type = infergate::redis::ReplyType::kBulkString; reply.text = std::move(value); return reply;
}
infergate::redis::Reply array(std::initializer_list<infergate::redis::Reply> values) {
    infergate::redis::Reply reply; reply.type = infergate::redis::ReplyType::kArray; reply.elements = values; return reply;
}
}

int main() {
    auto fake = std::make_shared<FakeExecutor>();
    fake->replies.push_back(integer(1));
    fake->replies.push_back(integer(3));
    infergate::redis::RedisFixedWindowRateLimiter limiter(fake, "ig", 2U, std::chrono::seconds(1));
    auto first = limiter.allow("tenant-a");
    auto third = limiter.allow("tenant-a");
    if (!first.ok() || !first.value() || !third.ok() || third.value()) {
        std::cerr << "rate limit 语义失败\n"; return EXIT_FAILURE;
    }
    if (fake->commands[0].size() < 5U || fake->commands[0][0] != "EVAL" ||
        fake->commands[0][3] != "ig:rate:tenant-a") {
        std::cerr << "rate limit Redis key/script 参数失败\n"; return EXIT_FAILURE;
    }

    auto idem = std::make_shared<FakeExecutor>();
    idem->replies.push_back(array({text("STARTED"), text("41")}));
    idem->replies.push_back(array({text("IN_PROGRESS")}));
    idem->replies.push_back(integer(1));
    idem->replies.push_back(array({text("REPLAY"), text("200"), text("{\"ok\":true}")}));
    idem->replies.push_back(array({text("CONFLICT")}));
    idem->replies.push_back(integer(0));
    infergate::redis::RedisIdempotencyStore store(idem, "ig", std::chrono::seconds(30),
                                                  std::chrono::seconds(60));
    auto started = store.begin("alice:key-1", "fp1");
    auto running = store.begin("alice:key-1", "fp1");
    if (!started.ok() || started.value().kind != infergate::security::IdempotencyDecisionKind::kStarted ||
        !running.ok() || running.value().kind != infergate::security::IdempotencyDecisionKind::kInProgress) {
        std::cerr << "idempotency begin 语义失败\n"; return EXIT_FAILURE;
    }
    auto status = store.complete("alice:key-1", "fp1", started.value().attempt_id, {200, "{\"ok\":true}"});
    if (!status.ok()) { std::cerr << "complete 失败\n"; return EXIT_FAILURE; }
    auto replay = store.begin("alice:key-1", "fp1");
    if (!replay.ok() || replay.value().kind != infergate::security::IdempotencyDecisionKind::kReplay ||
        !replay.value().response.has_value() || replay.value().response->status_code != 200) {
        std::cerr << "replay 失败\n"; return EXIT_FAILURE;
    }
    auto conflict = store.begin("alice:key-1", "different");
    if (!conflict.ok() || conflict.value().kind != infergate::security::IdempotencyDecisionKind::kConflict) {
        std::cerr << "conflict 失败\n"; return EXIT_FAILURE;
    }
    auto abort = store.abort("alice:key-1", "fp1", started.value().attempt_id);
    if (abort.ok() || abort.code() != nebula::base::StatusCode::kNotFound) {
        std::cerr << "stale abort fencing 语义失败\n"; return EXIT_FAILURE;
    }
    if (idem->commands.front()[3] != "ig:idem:alice:key-1") {
        std::cerr << "idempotency namespace 失败\n"; return EXIT_FAILURE;
    }
    // begin() must ship both windows. EVAL arg layout:
    //   [0]=EVAL [1]=script [2]=numkeys [3]=KEYS[1] [4]=KEYS[2]
    //   [5]=fingerprint [6]=RUNNING owner-lease TTL (30s) [7]=DONE replay TTL (60s)
    // The two TTLs must differ by design (see RedisIdempotencyStore).
    const auto& begin_cmd = idem->commands.front();
    if (begin_cmd.size() < 8U || begin_cmd[6] != "30000" || begin_cmd[7] != "60000") {
        std::cerr << "idempotency TTL split 失败: argc=" << begin_cmd.size();
        for (std::size_t i = 0; i < begin_cmd.size(); ++i) {
            std::cerr << " [" << i << "]=" << begin_cmd[i];
        }
        std::cerr << '\n'; return EXIT_FAILURE;
    }

    // Transport-uncertainty retry: the idempotency Lua scripts are replay-safe
    // (attempt_id fencing), so a kUnavailable reply (send ok, recv lost) must be
    // re-issued once on a fresh connection rather than surfacing as a failure.
    // A non-kUnavailable error must NOT be retried.
    {
        // Emulate kUnavailable via a dedicated executor that fails the first
        // call (send ok, recv lost) and succeeds on the retry.
        class FlakyExecutor final : public infergate::redis::CommandExecutor {
          public:
            nebula::base::Result<infergate::redis::Reply> command(
                const std::vector<std::string>& args) override {
                (void)args;
                if (calls++ == 0) {
                    return nebula::base::Status(nebula::base::StatusCode::kUnavailable,
                                                "connection reset");
                }
                infergate::redis::Reply ok;
                ok.type = infergate::redis::ReplyType::kArray;
                ok.elements.push_back(text("STARTED"));
                ok.elements.push_back(text("7"));
                return ok;
            }
            int calls{0};
        };
        auto flaky_exec = std::make_shared<FlakyExecutor>();
        infergate::redis::RedisIdempotencyStore retry_store(flaky_exec, "ig",
                                                            std::chrono::seconds(30),
                                                            std::chrono::seconds(60));
        auto retried = retry_store.begin("retry", "fp");
        if (!retried.ok() ||
            retried.value().kind != infergate::security::IdempotencyDecisionKind::kStarted ||
            flaky_exec->calls != 2) {
            std::cerr << "幂等 EVAL 传输失败后未重试一次\n"; return EXIT_FAILURE;
        }
    }
    std::cout << "REDIS_DISTRIBUTED_STATE_OK\n";
    return EXIT_SUCCESS;
}
