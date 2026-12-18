#include "scheduler_json.h"

#include <cmath>
#include <fstream>
#include <set>
#include <sstream>
#include <utility>

#include "infergate/scheduler/scheduler_types.h"
#include "nebula/base/status.h"

// Config loading and the JSON field helpers it shares with scheduler_wire.cpp.
// Split out of scheduler_types.cpp so the scheduling policy
// (backendEligibleForRequest / backendSchedulingScore) is not buried under
// ~300 lines of field validation.

namespace infergate::scheduler {
namespace {

using infergate::json::Value;
using nebula::base::Result;
using nebula::base::Status;
using nebula::base::StatusCode;
using json_detail::invalid;
using json_detail::optionalBool;
using json_detail::optionalDouble;
using json_detail::optionalUnsigned;
using json_detail::requireField;
using json_detail::requireString;
using json_detail::requireUnsigned;

Result<std::vector<std::string>> parseModels(const Value::Object& object) {
    auto field = requireField(object, "models");
    if (!field.ok()) {
        return field.status();
    }
    if (!field.value()->isArray() || field.value()->asArray().empty()) {
        return invalid("models must be a non-empty string array");
    }
    std::set<std::string, std::less<>> unique;
    std::vector<std::string> models;
    for (const Value& item : field.value()->asArray()) {
        if (!item.isString() || item.asString().empty()) {
            return invalid("every models entry must be a non-empty string");
        }
        if (!unique.insert(item.asString()).second) {
            return invalid("models contains duplicate model: " + item.asString());
        }
        models.push_back(item.asString());
    }
    return models;
}

}  // namespace

namespace json_detail {

Status invalid(std::string message) {
    return Status(StatusCode::kInvalidArgument, std::move(message));
}

Result<const Value*> requireField(const Value::Object& object, std::string_view name) {
    const auto iterator = object.find(name);
    if (iterator == object.end()) {
        return invalid("Missing field '" + std::string(name) + "'");
    }
    return &iterator->second;
}

Result<std::string> requireString(const Value::Object& object, std::string_view name) {
    auto field = requireField(object, name);
    if (!field.ok()) {
        return field.status();
    }
    if (!field.value()->isString() || field.value()->asString().empty()) {
        return invalid("Field '" + std::string(name) + "' must be a non-empty string");
    }
    return field.value()->asString();
}

Result<std::uint64_t> requireUnsigned(const Value::Object& object, std::string_view name,
                                      std::uint64_t minimum, std::uint64_t maximum) {
    auto field = requireField(object, name);
    if (!field.ok()) {
        return field.status();
    }
    if (!field.value()->isNumber()) {
        return invalid("Field '" + std::string(name) + "' must be numeric");
    }
    const double value = field.value()->asNumber();
    if (!std::isfinite(value) || std::floor(value) != value || value < 0.0 ||
        value < static_cast<double>(minimum) || value > static_cast<double>(maximum)) {
        return invalid("Field '" + std::string(name) + "' is out of range");
    }
    return static_cast<std::uint64_t>(value);
}

Result<double> optionalDouble(const Value::Object& object, std::string_view name,
                              double default_value, double minimum, double maximum) {
    const auto iterator = object.find(name);
    if (iterator == object.end()) {
        return default_value;
    }
    if (!iterator->second.isNumber()) {
        return invalid("Field '" + std::string(name) + "' must be numeric");
    }
    const double value = iterator->second.asNumber();
    if (!std::isfinite(value) || value < minimum || value > maximum) {
        return invalid("Field '" + std::string(name) + "' is out of range");
    }
    return value;
}

Result<std::uint64_t> optionalUnsigned(const Value::Object& object, std::string_view name,
                                       std::uint64_t default_value, std::uint64_t minimum,
                                       std::uint64_t maximum) {
    if (!object.contains(name)) {
        return default_value;
    }
    return requireUnsigned(object, name, minimum, maximum);
}

Result<std::vector<std::string>> optionalStringArray(const Value::Object& object,
                                                      std::string_view name) {
    const auto iterator = object.find(name);
    if (iterator == object.end()) {
        return std::vector<std::string>{};
    }
    if (!iterator->second.isArray()) {
        return invalid("Field '" + std::string(name) + "' must be a string array");
    }
    std::set<std::string, std::less<>> unique;
    std::vector<std::string> values;
    for (const auto& item : iterator->second.asArray()) {
        if (!item.isString() || item.asString().empty()) {
            return invalid("Field '" + std::string(name) +
                           "' may contain only non-empty strings");
        }
        if (!unique.insert(item.asString()).second) {
            return invalid("Field '" + std::string(name) + "' contains duplicate item: " +
                           item.asString());
        }
        values.push_back(item.asString());
    }
    return values;
}

Result<bool> optionalBool(const Value::Object& object, std::string_view name,
                          bool default_value) {
    const auto iterator = object.find(name);
    if (iterator == object.end()) {
        return default_value;
    }
    if (!iterator->second.isBool()) {
        return invalid("Field '" + std::string(name) + "' must be a boolean");
    }
    return iterator->second.asBool();
}

Result<Value::Object> parseObjectPayload(std::string_view payload, std::string_view name) {
    auto parsed = infergate::json::parse(payload);
    if (!parsed.ok()) {
        return parsed.status();
    }
    if (!parsed.value().isObject()) {
        return invalid(std::string(name) + " must be a JSON object");
    }
    return parsed.value().asObject();
}

Result<BackendInfo> parseBackend(const Value& value) {
    if (!value.isObject()) {
        return invalid("backend must be a JSON object");
    }
    const auto& object = value.asObject();
    BackendInfo backend;

    auto backend_id = requireString(object, "backend_id");
    auto host = requireString(object, "host");
    auto port = requireUnsigned(object, "port", 1U, 65535U);
    auto models = parseModels(object);
    auto capacity = optionalUnsigned(object, "capacity", 1U, 1U, 1000000U);
    auto active = optionalUnsigned(object, "active_leases", 0U, 0U, 1000000U);
    auto queue_depth = optionalUnsigned(object, "queue_depth", 0U, 0U, 1000000U);
    auto ttft = optionalDouble(object, "ewma_ttft_ms", 500.0, 0.0, 3600000.0);
    auto error_rate = optionalDouble(object, "recent_error_rate", 0.0, 0.0, 1.0);
    auto max_context =
        optionalUnsigned(object, "max_context_tokens", 8192U, 1U, 100000000U);
    auto max_output = optionalUnsigned(object, "max_output_tokens", 2048U, 1U, 100000000U);
    auto supports_streaming = optionalBool(object, "supports_streaming", true);
    auto supports_tools = optionalBool(object, "supports_tools", false);
    auto kv_capacity =
        optionalUnsigned(object, "kv_cache_capacity_tokens", 0U, 0U, 100000000000ULL);
    auto kv_used =
        optionalUnsigned(object, "kv_cache_used_tokens", 0U, 0U, 100000000000ULL);
    auto cached_prefixes = optionalStringArray(object, "cached_prefixes");

    if (!backend_id.ok()) return backend_id.status();
    if (!host.ok()) return host.status();
    if (!port.ok()) return port.status();
    if (!models.ok()) return models.status();
    if (!capacity.ok()) return capacity.status();
    if (!active.ok()) return active.status();
    if (!queue_depth.ok()) return queue_depth.status();
    if (!ttft.ok()) return ttft.status();
    if (!error_rate.ok()) return error_rate.status();
    if (!max_context.ok()) return max_context.status();
    if (!max_output.ok()) return max_output.status();
    if (!supports_streaming.ok()) return supports_streaming.status();
    if (!supports_tools.ok()) return supports_tools.status();
    if (!kv_capacity.ok()) return kv_capacity.status();
    if (!kv_used.ok()) return kv_used.status();
    if (!cached_prefixes.ok()) return cached_prefixes.status();

    backend.backend_id = std::move(backend_id.value());
    backend.host = std::move(host.value());
    backend.port = static_cast<std::uint16_t>(port.value());
    backend.models = std::move(models.value());
    backend.capacity = static_cast<std::size_t>(capacity.value());
    backend.active_leases = static_cast<std::size_t>(active.value());
    backend.queue_depth = static_cast<std::size_t>(queue_depth.value());
    backend.ewma_ttft_ms = ttft.value();
    backend.recent_error_rate = error_rate.value();
    backend.capabilities.max_context_tokens =
        static_cast<std::size_t>(max_context.value());
    backend.capabilities.max_output_tokens =
        static_cast<std::size_t>(max_output.value());
    backend.capabilities.supports_streaming = supports_streaming.value();
    backend.capabilities.supports_tools = supports_tools.value();
    backend.kv_cache_capacity_tokens = static_cast<std::size_t>(kv_capacity.value());
    backend.kv_cache_used_tokens = static_cast<std::size_t>(kv_used.value());
    backend.cached_prefixes = std::move(cached_prefixes.value());

    if (const auto iterator = object.find("lifecycle"); iterator != object.end()) {
        if (!iterator->second.isString()) {
            return invalid("lifecycle must be a string");
        }
        auto parsed = parseLifecycleState(iterator->second.asString());
        if (!parsed.ok()) return parsed.status();
        backend.lifecycle = parsed.value();
    }
    if (const auto iterator = object.find("health"); iterator != object.end()) {
        if (!iterator->second.isString()) {
            return invalid("health must be a string");
        }
        auto parsed = parseHealthState(iterator->second.asString());
        if (!parsed.ok()) return parsed.status();
        backend.health = parsed.value();
    }
    if (const auto iterator = object.find("circuit"); iterator != object.end()) {
        if (!iterator->second.isString()) {
            return invalid("circuit must be a string");
        }
        auto parsed = parseCircuitState(iterator->second.asString());
        if (!parsed.ok()) return parsed.status();
        backend.circuit = parsed.value();
    }
    if (backend.active_leases > backend.capacity) {
        return invalid("active_leases must not exceed capacity");
    }
    if (backend.capabilities.max_output_tokens > backend.capabilities.max_context_tokens) {
        return invalid("max_output_tokens must not exceed max_context_tokens");
    }
    if (backend.kv_cache_capacity_tokens > 0U &&
        backend.kv_cache_used_tokens > backend.kv_cache_capacity_tokens) {
        return invalid("kv_cache_used_tokens must not exceed kv_cache_capacity_tokens");
    }
    return backend;
}

Value backendToJson(const BackendInfo& backend) {
    Value::Array models;
    for (const auto& model : backend.models) {
        models.emplace_back(model);
    }
    Value::Object object;
    object.emplace("backend_id", Value(backend.backend_id));
    object.emplace("host", Value(backend.host));
    object.emplace("port", Value(static_cast<std::int64_t>(backend.port)));
    object.emplace("models", Value(std::move(models)));
    object.emplace("capacity", Value(static_cast<std::int64_t>(backend.capacity)));
    object.emplace("active_leases", Value(static_cast<std::int64_t>(backend.active_leases)));
    object.emplace("queue_depth", Value(static_cast<std::int64_t>(backend.queue_depth)));
    object.emplace("ewma_ttft_ms", Value(backend.ewma_ttft_ms));
    object.emplace("recent_error_rate", Value(backend.recent_error_rate));
    object.emplace("max_context_tokens",
                   Value(static_cast<std::int64_t>(backend.capabilities.max_context_tokens)));
    object.emplace("max_output_tokens",
                   Value(static_cast<std::int64_t>(backend.capabilities.max_output_tokens)));
    object.emplace("supports_streaming", Value(backend.capabilities.supports_streaming));
    object.emplace("supports_tools", Value(backend.capabilities.supports_tools));
    object.emplace("kv_cache_capacity_tokens",
                   Value(static_cast<std::int64_t>(backend.kv_cache_capacity_tokens)));
    object.emplace("kv_cache_used_tokens",
                   Value(static_cast<std::int64_t>(backend.kv_cache_used_tokens)));
    Value::Array cached_prefixes;
    for (const auto& prefix : backend.cached_prefixes) {
        cached_prefixes.emplace_back(prefix);
    }
    object.emplace("cached_prefixes", Value(std::move(cached_prefixes)));
    object.emplace("lifecycle", Value(std::string(lifecycleStateName(backend.lifecycle))));
    object.emplace("health", Value(std::string(healthStateName(backend.health))));
    object.emplace("circuit", Value(std::string(circuitStateName(backend.circuit))));
    return Value(std::move(object));
}

}  // namespace json_detail

Result<SchedulerConfig> loadSchedulerConfig(const std::string& path) {
    using json_detail::invalid;
    using json_detail::optionalUnsigned;
    using json_detail::requireField;

    std::ifstream input(path);
    if (!input) {
        return Status(StatusCode::kNotFound, "Failed to open scheduler config: " + path);
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    auto parsed = infergate::json::parse(buffer.str());
    if (!parsed.ok()) {
        return parsed.status();
    }
    if (!parsed.value().isObject()) {
        return invalid("Scheduler config root must be a JSON object");
    }
    const auto& object = parsed.value().asObject();
    auto backends_field = requireField(object, "backends");
    if (!backends_field.ok()) {
        return backends_field.status();
    }
    if (!backends_field.value()->isArray() || backends_field.value()->asArray().empty()) {
        return invalid("backends must be a non-empty array");
    }

    SchedulerConfig config;
    // Default must match SchedulerCore's constructor default so a config that
    // omits lease_ttl_ms yields the same reaper cadence as an embedded core.
    auto ttl = optionalUnsigned(object, "lease_ttl_ms", 5000U, 100U, 600000U);
    if (!ttl.ok()) {
        return ttl.status();
    }
    config.lease_ttl = std::chrono::milliseconds(ttl.value());
    if (const auto redis = object.find("redis"); redis != object.end()) {
        if (!redis->second.isObject()) {
            return invalid("redis must be a JSON object");
        }
        const auto& redis_object = redis->second.asObject();
        config.redis.enabled = true;
        for (const auto& [field, value] : redis_object) {
            if (field == "host") {
                if (!value.isString()) return invalid("redis.host must be a string");
                config.redis.host = value.asString();
            } else if (field == "port") {
                if (!value.isNumber()) return invalid("redis.port must be a number");
                const auto port = value.asNumber();
                if (port <= 0.0 || port > 65535.0 ||
                    port != static_cast<double>(static_cast<int>(port))) {
                    return invalid("redis.port must be an integer between 1 and 65535");
                }
                config.redis.port = static_cast<std::uint16_t>(port);
            } else if (field == "password") {
                if (!value.isString()) return invalid("redis.password must be a string");
                config.redis.password = value.asString();
            } else if (field == "database") {
                if (!value.isNumber()) return invalid("redis.database must be a number");
                const auto database = value.asNumber();
                if (database < 0.0 ||
                    database != static_cast<double>(static_cast<int>(database))) {
                    return invalid("redis.database must be a non-negative integer");
                }
                config.redis.database = static_cast<int>(database);
            } else if (field == "key_prefix") {
                if (!value.isString()) return invalid("redis.key_prefix must be a string");
                config.redis.key_prefix = value.asString();
            } else {
                return invalid("Unknown scheduler redis field: " + field);
            }
        }
    }
    for (const Value& item : backends_field.value()->asArray()) {
        auto backend = json_detail::parseBackend(item);
        if (!backend.ok()) {
            return backend.status();
        }
        config.backends.push_back(std::move(backend.value()));
    }
    return config;
}

}  // namespace infergate::scheduler
