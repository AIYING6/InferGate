#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <unistd.h>

#include "infergate/redis/distributed_state.h"
#include "infergate/redis/redis_client.h"

namespace {

std::uint16_t parsePort(const char* text) {
    const long value = std::strtol(text, nullptr, 10);
    if (value <= 0 || value > 65535) {
        throw std::invalid_argument("Invalid Redis port");
    }
    return static_cast<std::uint16_t>(value);
}

bool expect(bool condition, std::string_view message) {
    if (!condition) {
        std::cerr << "REDIS_REALITY_FAIL " << message << '\n';
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        infergate::redis::RedisClientOptions options;
        if (argc > 1) options.host = argv[1];
        if (argc > 2) options.port = parsePort(argv[2]);
        if (argc > 3 && std::string(argv[3]) != "-") options.password = argv[3];
        if (argc > 4) options.database = std::stoi(argv[4]);
        options.timeout_ms = 1500;

        auto client = std::make_shared<infergate::redis::RedisClient>(options);
        auto pong = client->command({"PING"});
        if (!expect(pong.ok(), pong.ok() ? "" : pong.status().toString())) return EXIT_FAILURE;
        if (!expect((pong.value().type == infergate::redis::ReplyType::kSimpleString ||
                     pong.value().type == infergate::redis::ReplyType::kBulkString) &&
                        pong.value().text == "PONG",
                    "PING did not return PONG")) {
            return EXIT_FAILURE;
        }

        const std::string prefix = "infergate:redis-probe:" + std::to_string(::getpid());
        infergate::redis::RedisFixedWindowRateLimiter limiter(
            client, prefix, 2U, std::chrono::milliseconds(3000));
        auto a1 = limiter.allow("subject-A");
        auto a2 = limiter.allow("subject-A");
        auto a3 = limiter.allow("subject-A");
        if (!expect(a1.ok() && a1.value(), "rate request #1 should be allowed") ||
            !expect(a2.ok() && a2.value(), "rate request #2 should be allowed") ||
            !expect(a3.ok() && !a3.value(), "rate request #3 should be rejected")) {
            return EXIT_FAILURE;
        }

        infergate::redis::RedisIdempotencyStore idem(
            client, prefix, std::chrono::seconds(30), std::chrono::seconds(120));
        const std::string key = "subject-A:req-1";
        const std::string fingerprint = "fp-A";
        auto begin1 = idem.begin(key, fingerprint);
        auto begin2 = idem.begin(key, fingerprint);
        auto conflict = idem.begin(key, "fp-B");
        if (!expect(begin1.ok() && begin1.value().kind == infergate::security::IdempotencyDecisionKind::kStarted,
                    "first begin should return STARTED") ||
            !expect(begin2.ok() && begin2.value().kind == infergate::security::IdempotencyDecisionKind::kInProgress,
                    "second begin with same fingerprint should return IN_PROGRESS") ||
            !expect(conflict.ok() && conflict.value().kind == infergate::security::IdempotencyDecisionKind::kConflict,
                    "different fingerprint should return CONFLICT")) {
            return EXIT_FAILURE;
        }

        auto status = idem.complete(key, fingerprint, begin1.value().attempt_id, infergate::security::CachedHttpResponse{200, "{\"ok\":true}"});
        if (!expect(status.ok(), status.toString())) return EXIT_FAILURE;
        auto replay = idem.begin(key, fingerprint);
        if (!expect(replay.ok() && replay.value().kind == infergate::security::IdempotencyDecisionKind::kReplay,
                    "complete should be followed by REPLAY")) {
            return EXIT_FAILURE;
        }
        if (!expect(replay.value().response.has_value() && replay.value().response->status_code == 200 &&
                        replay.value().response->body == "{\"ok\":true}",
                    "REPLAY response mismatch")) {
            return EXIT_FAILURE;
        }

        (void)client->command({"DEL", prefix + ":rate:subject-A", prefix + ":idem:" + key});
        std::cout << "REDIS_EXTERNAL_REALITY_OK"
                  << " host=" << options.host
                  << " port=" << options.port
                  << " rate=allow,allow,reject"
                  << " idempotency=STARTED,IN_PROGRESS,CONFLICT,REPLAY\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << "REDIS_REALITY_FAIL exception=" << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
