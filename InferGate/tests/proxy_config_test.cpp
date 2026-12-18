#include <cstdlib>
#include <fstream>
#include <string>

#include "infergate/proxy/proxy_config.h"
#include "test_support.h"

namespace {

const std::string kPath = "/tmp/infergate_proxy_config_test.json";

void writeConfig(const std::string& body) {
    std::ofstream output(kPath, std::ios::trunc);
    output << body;
}

}  // namespace

int main() {
    using infergate::proxy::loadProxyConfig;

    // 1. Minimal file: every key optional, defaults must match the CLI.
    writeConfig("{}");
    auto minimal = loadProxyConfig(kPath);
    INFERGATE_CHECK(minimal.ok());
    INFERGATE_CHECK(minimal.value().listen_port == 8080U);
    INFERGATE_CHECK(minimal.value().backend_host == "127.0.0.1");
    INFERGATE_CHECK(minimal.value().backend_port == 9001U);
    INFERGATE_CHECK(!minimal.value().options.use_scheduler);
    INFERGATE_CHECK(!minimal.value().options.require_auth);
    INFERGATE_CHECK(minimal.value().options.enable_idempotency);
    INFERGATE_CHECK(minimal.value().options.idempotency_running_ttl == std::chrono::seconds(120));
    INFERGATE_CHECK(minimal.value().options.idempotency_ttl == std::chrono::seconds(600));
    INFERGATE_CHECK(minimal.value().drain_window == std::chrono::seconds(30));

    // 2. Full file exercises every section.
    writeConfig(R"json({
      "listen_port": 18080,
      "backend": {"host": "10.0.0.5", "port": 19001},
      "drain_secs": 5,
      "stream_high_water_mark": 4096,
      "stream_hard_limit": 8192,
      "mode": "scheduler",
      "backend_request_timeout_ms": 5000,
      "backend_connections_per_endpoint": 8,
      "frontend_io_threads": 4,
      "backend_io_threads": 3,
      "console_access_log": true,
      "telemetry_jsonl_path": "/tmp/ig.jsonl",
      "auth": {"jwt_hs256_secret": "s3cret", "issuer": "iss", "audience": "aud"},
      "idempotency": {"enabled": true, "max_entries": 128,
                      "running_ttl_secs": 10, "done_ttl_secs": 20},
      "redis": {"enabled": true, "host": "redis.local", "port": 6380,
                "password": "pw", "database": 3, "key_prefix": "ig2",
                "rate_limit_rps": 50, "pool_size": 2, "worker_threads": 2,
                "queue_capacity": 64}
    })json");
    auto full = loadProxyConfig(kPath);
    INFERGATE_CHECK(full.ok());
    const auto& cfg = full.value();
    INFERGATE_CHECK(cfg.listen_port == 18080U);
    INFERGATE_CHECK(cfg.backend_host == "10.0.0.5");
    INFERGATE_CHECK(cfg.backend_port == 19001U);
    INFERGATE_CHECK(cfg.drain_window == std::chrono::seconds(5));
    INFERGATE_CHECK(cfg.options.use_scheduler);
    INFERGATE_CHECK(cfg.options.stream_high_water_mark == 4096U);
    INFERGATE_CHECK(cfg.options.stream_hard_limit == 8192U);
    INFERGATE_CHECK(cfg.options.backend_request_timeout == std::chrono::milliseconds(5000));
    INFERGATE_CHECK(cfg.options.backend_connections_per_endpoint == 8U);
    INFERGATE_CHECK(cfg.options.frontend_io_threads == 4U);
    INFERGATE_CHECK(cfg.options.backend_io_threads == 3U);
    INFERGATE_CHECK(cfg.options.console_access_log);
    INFERGATE_CHECK(cfg.options.telemetry_jsonl_path == "/tmp/ig.jsonl");
    INFERGATE_CHECK(cfg.options.require_auth);
    INFERGATE_CHECK(cfg.options.jwt_hs256_secret == "s3cret");
    INFERGATE_CHECK(cfg.options.jwt_issuer == std::optional<std::string>("iss"));
    INFERGATE_CHECK(cfg.options.jwt_audience == std::optional<std::string>("aud"));
    INFERGATE_CHECK(cfg.options.idempotency_max_entries == 128U);
    INFERGATE_CHECK(cfg.options.idempotency_running_ttl == std::chrono::seconds(10));
    INFERGATE_CHECK(cfg.options.idempotency_ttl == std::chrono::seconds(20));
    INFERGATE_CHECK(cfg.options.use_redis_distributed_state);
    INFERGATE_CHECK(cfg.options.redis_host == "redis.local");
    INFERGATE_CHECK(cfg.options.redis_port == 6380U);
    INFERGATE_CHECK(cfg.options.redis_password == "pw");
    INFERGATE_CHECK(cfg.options.redis_database == 3);
    INFERGATE_CHECK(cfg.options.redis_key_prefix == "ig2");
    INFERGATE_CHECK(cfg.options.distributed_rate_limit_rps == 50U);
    INFERGATE_CHECK(cfg.options.redis_connection_pool_size == 2U);
    INFERGATE_CHECK(cfg.options.redis_worker_threads == 2U);
    INFERGATE_CHECK(cfg.options.redis_task_queue_capacity == 64U);

    // 3. Empty auth secret must NOT enable auth (common container pattern).
    writeConfig(R"json({"auth": {"jwt_hs256_secret": ""}})json");
    auto no_auth = loadProxyConfig(kPath);
    INFERGATE_CHECK(no_auth.ok());
    INFERGATE_CHECK(!no_auth.value().options.require_auth);

    // 4. Unknown keys are rejected at every level so typos fail fast.
    writeConfig(R"json({"backend_ports": 9001})json");
    INFERGATE_CHECK(!loadProxyConfig(kPath).ok());
    writeConfig(R"json({"backend": {"host": "h", "prot": 1}})json");
    INFERGATE_CHECK(!loadProxyConfig(kPath).ok());
    writeConfig(R"json({"redis": {"enable": true}})json");
    INFERGATE_CHECK(!loadProxyConfig(kPath).ok());

    // 5. Type and range validation.
    writeConfig(R"json({"listen_port": 70000})json");
    INFERGATE_CHECK(!loadProxyConfig(kPath).ok());
    writeConfig(R"json({"listen_port": "8080"})json");
    INFERGATE_CHECK(!loadProxyConfig(kPath).ok());
    writeConfig(R"json({"mode": "sched"})json");
    INFERGATE_CHECK(!loadProxyConfig(kPath).ok());
    writeConfig(R"json({"frontend_io_threads": 0})json");
    INFERGATE_CHECK(!loadProxyConfig(kPath).ok());
    writeConfig(R"json({"drain_secs": -1})json");
    INFERGATE_CHECK(!loadProxyConfig(kPath).ok());

    // 6. Malformed JSON and missing file.
    writeConfig("{not json");
    INFERGATE_CHECK(!loadProxyConfig(kPath).ok());
    INFERGATE_CHECK(!loadProxyConfig("/tmp/definitely_missing_proxy_config.json").ok());

    std::remove(kPath.c_str());
    return EXIT_SUCCESS;
}
