#include "infergate/proxy/proxy_config.h"

#include <chrono>
#include <cmath>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "nebula/json/value.h"

namespace infergate::proxy {
namespace {

using nebula::base::Result;
using nebula::base::Status;
using nebula::base::StatusCode;
using nebula::json::Value;

Status invalid(std::string message) {
    return Status(StatusCode::kInvalidArgument, std::move(message));
}

// Rejects keys that are not in `allowed`. Catching typos at startup is the
// whole point of having a config file; silently ignoring "backend_ports"
// would send traffic to the default 9001 and look like a routing bug.
Status rejectUnknownKeys(const Value::Object& object, const char* section,
                         std::set<std::string, std::less<>> allowed) {
    for (const auto& [key, value] : object) {
        (void)value;
        if (!allowed.contains(key)) {
            return invalid(std::string("Unknown key '") + key + "' in " + section);
        }
    }
    return Status::okStatus();
}

Result<std::uint64_t> unsignedField(const Value::Object& object, std::string_view name,
                                    std::uint64_t fallback, std::uint64_t minimum,
                                    std::uint64_t maximum) {
    const auto iterator = object.find(name);
    if (iterator == object.end()) return fallback;
    const Value& field = iterator->second;
    if (!field.isNumber()) {
        return invalid("Field '" + std::string(name) + "' must be numeric");
    }
    const double value = field.asNumber();
    if (!std::isfinite(value) || std::floor(value) != value || value < 0.0 ||
        value < static_cast<double>(minimum) || value > static_cast<double>(maximum)) {
        return invalid("Field '" + std::string(name) + "' is out of range");
    }
    return static_cast<std::uint64_t>(value);
}

Result<bool> boolField(const Value::Object& object, std::string_view name, bool fallback) {
    const auto iterator = object.find(name);
    if (iterator == object.end()) return fallback;
    if (!iterator->second.isBool()) {
        return invalid("Field '" + std::string(name) + "' must be a boolean");
    }
    return iterator->second.asBool();
}

Result<std::string> stringField(const Value::Object& object, std::string_view name,
                                std::string fallback) {
    const auto iterator = object.find(name);
    if (iterator == object.end()) return fallback;
    if (!iterator->second.isString()) {
        return invalid("Field '" + std::string(name) + "' must be a string");
    }
    return iterator->second.asString();
}

Result<const Value::Object*> objectField(const Value::Object& object, std::string_view name) {
    const auto iterator = object.find(name);
    if (iterator == object.end()) return static_cast<const Value::Object*>(nullptr);
    if (!iterator->second.isObject()) {
        return invalid("Field '" + std::string(name) + "' must be an object");
    }
    return &iterator->second.asObject();
}

Result<std::uint16_t> portField(const Value::Object& object, std::string_view name,
                                std::uint16_t fallback) {
    auto port = unsignedField(object, name, fallback, 1U, 65535U);
    if (!port.ok()) return port.status();
    return static_cast<std::uint16_t>(port.value());
}

}  // namespace

Result<ProxyStartupConfig> loadProxyConfig(const std::string& path) {
    std::ifstream input(path);
    if (!input) {
        return Status(StatusCode::kNotFound, "Failed to open proxy config: " + path);
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    auto parsed = nebula::json::parse(buffer.str());
    if (!parsed.ok()) return parsed.status();
    if (!parsed.value().isObject()) {
        return invalid("Proxy config root must be a JSON object");
    }
    const Value::Object& root = parsed.value().asObject();

    if (auto check = rejectUnknownKeys(root, "proxy config",
                                       {"listen_port", "backend", "drain_secs",
                                        "stream_high_water_mark", "stream_hard_limit", "mode",
                                        "auth", "idempotency", "redis",
                                        "backend_request_timeout_ms",
                                        "backend_connections_per_endpoint",
                                        "frontend_io_threads", "backend_io_threads",
                                        "console_access_log", "telemetry_jsonl_path"});
        !check.ok()) {
        return check;
    }

    ProxyStartupConfig config;
    if (auto port = portField(root, "listen_port", config.listen_port); !port.ok()) {
        return port.status();
    } else {
        config.listen_port = port.value();
    }

    if (auto drain = unsignedField(root, "drain_secs", 30U, 0U, 3600U); !drain.ok()) {
        return drain.status();
    } else {
        config.drain_window = std::chrono::seconds(drain.value());
    }

    auto high_water = unsignedField(root, "stream_high_water_mark",
                                    config.options.stream_high_water_mark, 1U, 1ULL << 32U);
    if (!high_water.ok()) return high_water.status();
    config.options.stream_high_water_mark = static_cast<std::size_t>(high_water.value());

    auto hard_limit = unsignedField(root, "stream_hard_limit", config.options.stream_hard_limit,
                                    1U, 1ULL << 32U);
    if (!hard_limit.ok()) return hard_limit.status();
    config.options.stream_hard_limit = static_cast<std::size_t>(hard_limit.value());

    if (auto mode = stringField(root, "mode", "direct"); !mode.ok()) {
        return mode.status();
    } else if (mode.value() == "scheduler") {
        config.options.use_scheduler = true;
    } else if (mode.value() != "direct") {
        return invalid("Field 'mode' must be \"direct\" or \"scheduler\"");
    }

    auto timeout = unsignedField(root, "backend_request_timeout_ms",
                                 static_cast<std::uint64_t>(
                                     config.options.backend_request_timeout.count()),
                                 1U, 3600000U);
    if (!timeout.ok()) return timeout.status();
    config.options.backend_request_timeout = std::chrono::milliseconds(timeout.value());

    auto connections = unsignedField(root, "backend_connections_per_endpoint",
                                     config.options.backend_connections_per_endpoint, 1U, 1024U);
    if (!connections.ok()) return connections.status();
    config.options.backend_connections_per_endpoint = static_cast<std::size_t>(connections.value());

    auto frontend = unsignedField(root, "frontend_io_threads", config.options.frontend_io_threads,
                                  1U, 256U);
    if (!frontend.ok()) return frontend.status();
    config.options.frontend_io_threads = static_cast<std::size_t>(frontend.value());

    auto backend_threads = unsignedField(root, "backend_io_threads",
                                         config.options.backend_io_threads, 1U, 256U);
    if (!backend_threads.ok()) return backend_threads.status();
    config.options.backend_io_threads = static_cast<std::size_t>(backend_threads.value());

    if (auto access_log = boolField(root, "console_access_log", false); !access_log.ok()) {
        return access_log.status();
    } else {
        config.options.console_access_log = access_log.value();
    }

    if (auto telemetry = stringField(root, "telemetry_jsonl_path", ""); !telemetry.ok()) {
        return telemetry.status();
    } else {
        config.options.telemetry_jsonl_path = telemetry.value();
    }

    // backend
    if (auto backend = objectField(root, "backend"); !backend.ok()) {
        return backend.status();
    } else if (backend.value() != nullptr) {
        if (auto check = rejectUnknownKeys(*backend.value(), "backend", {"host", "port"});
            !check.ok()) {
            return check;
        }
        if (auto host = stringField(*backend.value(), "host", config.backend_host); !host.ok()) {
            return host.status();
        } else {
            config.backend_host = host.value();
        }
        if (auto port = portField(*backend.value(), "port", config.backend_port); !port.ok()) {
            return port.status();
        } else {
            config.backend_port = port.value();
        }
    }

    // auth
    if (auto auth = objectField(root, "auth"); !auth.ok()) {
        return auth.status();
    } else if (auth.value() != nullptr) {
        if (auto check = rejectUnknownKeys(*auth.value(), "auth",
                                           {"jwt_hs256_secret", "issuer", "audience"});
            !check.ok()) {
            return check;
        }
        if (auto secret = stringField(*auth.value(), "jwt_hs256_secret", ""); !secret.ok()) {
            return secret.status();
        } else {
            config.options.jwt_hs256_secret = secret.value();
            config.options.require_auth = !secret.value().empty();
        }
        if (auto issuer = stringField(*auth.value(), "issuer", ""); !issuer.ok()) {
            return issuer.status();
        } else if (!issuer.value().empty()) {
            config.options.jwt_issuer = issuer.value();
        }
        if (auto audience = stringField(*auth.value(), "audience", ""); !audience.ok()) {
            return audience.status();
        } else if (!audience.value().empty()) {
            config.options.jwt_audience = audience.value();
        }
    }

    // idempotency
    if (auto idem = objectField(root, "idempotency"); !idem.ok()) {
        return idem.status();
    } else if (idem.value() != nullptr) {
        if (auto check = rejectUnknownKeys(*idem.value(), "idempotency",
                                           {"enabled", "max_entries", "running_ttl_secs",
                                            "done_ttl_secs"});
            !check.ok()) {
            return check;
        }
        if (auto enabled = boolField(*idem.value(), "enabled", true); !enabled.ok()) {
            return enabled.status();
        } else {
            config.options.enable_idempotency = enabled.value();
        }
        auto max_entries = unsignedField(*idem.value(), "max_entries",
                                         config.options.idempotency_max_entries, 1U, 1ULL << 24U);
        if (!max_entries.ok()) return max_entries.status();
        config.options.idempotency_max_entries = static_cast<std::size_t>(max_entries.value());
        auto running = unsignedField(*idem.value(), "running_ttl_secs",
                                     static_cast<std::uint64_t>(
                                         config.options.idempotency_running_ttl.count()),
                                     1U, 86400U);
        if (!running.ok()) return running.status();
        config.options.idempotency_running_ttl = std::chrono::seconds(running.value());
        auto done = unsignedField(*idem.value(), "done_ttl_secs",
                                  static_cast<std::uint64_t>(
                                      config.options.idempotency_ttl.count()),
                                  1U, 604800U);
        if (!done.ok()) return done.status();
        config.options.idempotency_ttl = std::chrono::seconds(done.value());
    }

    // redis
    if (auto redis = objectField(root, "redis"); !redis.ok()) {
        return redis.status();
    } else if (redis.value() != nullptr) {
        if (auto check = rejectUnknownKeys(*redis.value(), "redis",
                                           {"enabled", "host", "port", "password", "database",
                                            "key_prefix", "rate_limit_rps", "pool_size",
                                            "worker_threads", "queue_capacity"});
            !check.ok()) {
            return check;
        }
        if (auto enabled = boolField(*redis.value(), "enabled", false); !enabled.ok()) {
            return enabled.status();
        } else {
            config.options.use_redis_distributed_state = enabled.value();
        }
        if (auto host = stringField(*redis.value(), "host", config.options.redis_host); !host.ok()) {
            return host.status();
        } else {
            config.options.redis_host = host.value();
        }
        if (auto port = portField(*redis.value(), "port", config.options.redis_port); !port.ok()) {
            return port.status();
        } else {
            config.options.redis_port = port.value();
        }
        if (auto password = stringField(*redis.value(), "password", ""); !password.ok()) {
            return password.status();
        } else {
            config.options.redis_password = password.value();
        }
        auto database = unsignedField(*redis.value(), "database", 0U, 0U, 255U);
        if (!database.ok()) return database.status();
        config.options.redis_database = static_cast<int>(database.value());
        if (auto prefix = stringField(*redis.value(), "key_prefix", config.options.redis_key_prefix);
            !prefix.ok()) {
            return prefix.status();
        } else {
            config.options.redis_key_prefix = prefix.value();
        }
        auto rps = unsignedField(*redis.value(), "rate_limit_rps", 0U, 0U, 1000000U);
        if (!rps.ok()) return rps.status();
        config.options.distributed_rate_limit_rps = static_cast<std::size_t>(rps.value());
        auto pool = unsignedField(*redis.value(), "pool_size",
                                  config.options.redis_connection_pool_size, 1U, 256U);
        if (!pool.ok()) return pool.status();
        config.options.redis_connection_pool_size = static_cast<std::size_t>(pool.value());
        auto workers = unsignedField(*redis.value(), "worker_threads",
                                     config.options.redis_worker_threads, 1U, 256U);
        if (!workers.ok()) return workers.status();
        config.options.redis_worker_threads = static_cast<std::size_t>(workers.value());
        auto queue = unsignedField(*redis.value(), "queue_capacity",
                                   config.options.redis_task_queue_capacity, 1U, 1ULL << 24U);
        if (!queue.ok()) return queue.status();
        config.options.redis_task_queue_capacity = static_cast<std::size_t>(queue.value());
    }

    return config;
}

}  // namespace infergate::proxy
