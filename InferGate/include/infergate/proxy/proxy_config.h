#pragma once

#include <cstdint>
#include <string>

#include "infergate/proxy/proxy_server.h"
#include "nebula/base/result.h"

namespace infergate::proxy {

/**
 * Everything the proxy binary needs that ProxyOptions does not already carry:
 * the listen port and the default backend address. Loaded from a JSON file so
 * operators do not have to remember a 13-argument positional command line.
 */
struct ProxyStartupConfig {
    std::uint16_t listen_port{8080};
    std::string backend_host{"127.0.0.1"};
    std::uint16_t backend_port{9001};
    std::chrono::milliseconds drain_window{30000};
    ProxyOptions options;
};

/**
 * Parses a proxy JSON config. Every key is optional and falls back to the
 * same defaults as the positional CLI. Unknown keys are rejected so a typo
 * such as "backend_ports" fails at startup instead of silently using 9001.
 *
 * Schema (all keys optional):
 * {
 *   "listen_port": 8080,
 *   "backend": {"host": "127.0.0.1", "port": 9001},
 *   "drain_secs": 30,
 *   "stream_high_water_mark": 262144,
 *   "stream_hard_limit": 1048576,
 *   "mode": "direct" | "scheduler",
 *   "auth": {"jwt_hs256_secret": "...", "issuer": "...", "audience": "..."},
 *   "idempotency": {"enabled": true, "max_entries": 4096,
 *                   "running_ttl_secs": 120, "done_ttl_secs": 600},
 *   "redis": {"enabled": true, "host": "127.0.0.1", "port": 6379,
 *             "password": "...", "database": 0, "key_prefix": "infergate",
 *             "rate_limit_rps": 0, "pool_size": 4, "worker_threads": 4,
 *             "queue_capacity": 1024},
 *   "backend_request_timeout_ms": 30000,
 *   "backend_connections_per_endpoint": 4,
 *   "frontend_io_threads": 2,
 *   "backend_io_threads": 2,
 *   "console_access_log": false,
 *   "telemetry_jsonl_path": ""
 * }
 */
[[nodiscard]] nebula::base::Result<ProxyStartupConfig> loadProxyConfig(const std::string& path);

}  // namespace infergate::proxy
