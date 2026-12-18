#include "scheduler_json.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "infergate/scheduler/scheduler_types.h"

// JSON wire format for the scheduler's IPC messages (PickRequest / PickResult /
// CompletionReport / BackendTelemetryReport / BackendSnapshot). Kept separate
// from scheduler_types.cpp so that a change to the policy score and a change
// to an on-the-wire field are different diffs in different files.

namespace infergate::scheduler {

namespace {

using infergate::json::Value;
using nebula::base::Result;
using json_detail::invalid;
using json_detail::optionalBool;
using json_detail::optionalDouble;
using json_detail::optionalStringArray;
using json_detail::optionalUnsigned;
using json_detail::parseObjectPayload;
using json_detail::requireField;
using json_detail::requireString;
using json_detail::requireUnsigned;

// Block hashes are 64-bit and JSON numbers only carry 53 bits exactly, so they
// travel as 16-digit hex strings. This also keeps them greppable in logs.
std::string encodeBlockHash(std::uint64_t hash) {
    std::string out(16U, '0');
    for (std::size_t i = 16U; i-- > 0U;) {
        out[i] = "0123456789abcdef"[hash & 0xFULL];
        hash >>= 4U;
    }
    return out;
}

Result<std::uint64_t> decodeBlockHash(const std::string& text) {
    if (text.size() != 16U) {
        return invalid("prefix_blocks entries must be 16 hex characters");
    }
    std::uint64_t hash = 0U;
    for (char c : text) {
        std::uint64_t digit;
        if (c >= '0' && c <= '9') {
            digit = static_cast<std::uint64_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            digit = static_cast<std::uint64_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            digit = static_cast<std::uint64_t>(c - 'A' + 10);
        } else {
            return invalid("prefix_blocks entries must be hexadecimal");
        }
        hash = (hash << 4U) | digit;
    }
    return hash;
}

}  // namespace

std::string encodePickRequest(const PickRequest& request) {
    Value::Object object;
    object.emplace("model", Value(request.model));
    object.emplace("request_id", Value(request.request_id));
    object.emplace("estimated_input_tokens",
                   Value(static_cast<std::int64_t>(request.estimated_input_tokens)));
    object.emplace("max_output_tokens",
                   Value(static_cast<std::int64_t>(request.max_output_tokens)));
    object.emplace("requires_streaming", Value(request.requires_streaming));
    object.emplace("requires_tools", Value(request.requires_tools));
    object.emplace("prefix_cache_key", Value(request.prefix_cache_key));
    if (!request.prefix_blocks.empty()) {
        Value::Array blocks;
        for (const auto hash : request.prefix_blocks) {
            blocks.emplace_back(encodeBlockHash(hash));
        }
        object.emplace("prefix_blocks", Value(std::move(blocks)));
    }
    return infergate::json::stringify(Value(std::move(object)));
}

Result<PickRequest> decodePickRequest(std::string_view payload) {
    auto object = parseObjectPayload(payload, "PickRequest");
    if (!object.ok()) return object.status();
    auto model = requireString(object.value(), "model");
    auto request_id = requireString(object.value(), "request_id");
    if (!model.ok()) return model.status();
    if (!request_id.ok()) return request_id.status();
    auto input_tokens = optionalUnsigned(object.value(), "estimated_input_tokens", 0U, 0U,
                                         100000000U);
    auto output_tokens =
        optionalUnsigned(object.value(), "max_output_tokens", 0U, 0U, 100000000U);
    auto streaming = optionalBool(object.value(), "requires_streaming", false);
    auto tools = optionalBool(object.value(), "requires_tools", false);
    if (!input_tokens.ok()) return input_tokens.status();
    if (!output_tokens.ok()) return output_tokens.status();
    if (!streaming.ok()) return streaming.status();
    if (!tools.ok()) return tools.status();
    PickRequest request;
    request.model = std::move(model.value());
    request.request_id = std::move(request_id.value());
    request.estimated_input_tokens = static_cast<std::size_t>(input_tokens.value());
    request.max_output_tokens = static_cast<std::size_t>(output_tokens.value());
    request.requires_streaming = streaming.value();
    request.requires_tools = tools.value();
    if (const auto iterator = object.value().find("prefix_cache_key");
        iterator != object.value().end()) {
        if (!iterator->second.isString()) {
            return invalid("prefix_cache_key must be a string");
        }
        request.prefix_cache_key = iterator->second.asString();
    }
    if (const auto iterator = object.value().find("prefix_blocks");
        iterator != object.value().end()) {
        if (!iterator->second.isArray()) {
            return invalid("prefix_blocks must be an array");
        }
        for (const auto& item : iterator->second.asArray()) {
            if (!item.isString()) {
                return invalid("prefix_blocks entries must be strings");
            }
            auto hash = decodeBlockHash(item.asString());
            if (!hash.ok()) return hash.status();
            request.prefix_blocks.push_back(hash.value());
        }
        if (request.prefix_blocks.size() > 1000000U) {
            return invalid("prefix_blocks has too many entries");
        }
    }
    return request;
}

std::string encodePickResult(const PickResult& result) {
    Value::Object object;
    object.emplace("backend_id", Value(result.backend_id));
    object.emplace("endpoint", Value(result.endpoint));
    object.emplace("host", Value(result.host));
    object.emplace("port", Value(static_cast<std::int64_t>(result.port)));
    object.emplace("lease_id", Value(result.lease_id));
    object.emplace("lease_ttl_ms", Value(static_cast<std::int64_t>(result.lease_ttl.count())));
    object.emplace("policy_version", Value(static_cast<std::int64_t>(result.policy_version)));
    object.emplace("degraded", Value(result.degraded));
    object.emplace("local_fallback", Value(result.local_fallback));
    object.emplace("prefix_cache_affinity", Value(result.prefix_cache_affinity));
    object.emplace("prefix_affinity", Value(result.prefix_affinity));
    object.emplace("token_pressure", Value(result.token_pressure));
    return infergate::json::stringify(Value(std::move(object)));
}

Result<PickResult> decodePickResult(std::string_view payload) {
    auto object = parseObjectPayload(payload, "PickResult");
    if (!object.ok()) return object.status();
    auto backend_id = requireString(object.value(), "backend_id");
    auto endpoint = requireString(object.value(), "endpoint");
    auto host = requireString(object.value(), "host");
    auto port = requireUnsigned(object.value(), "port", 1U, 65535U);
    auto lease_id = requireString(object.value(), "lease_id");
    auto ttl = requireUnsigned(object.value(), "lease_ttl_ms", 0U, 600000U);
    auto version = requireUnsigned(object.value(), "policy_version", 0U,
                                   static_cast<std::uint64_t>(1ULL << 53U));
    auto degraded = optionalBool(object.value(), "degraded", false);
    auto local_fallback = optionalBool(object.value(), "local_fallback", false);
    auto prefix_affinity_bool = optionalBool(object.value(), "prefix_cache_affinity", false);
    auto prefix_affinity =
        optionalDouble(object.value(), "prefix_affinity", 0.0, 0.0, 1.0);
    auto token_pressure =
        optionalDouble(object.value(), "token_pressure", 0.0, 0.0, 1000000.0);
    if (!backend_id.ok()) return backend_id.status();
    if (!endpoint.ok()) return endpoint.status();
    if (!host.ok()) return host.status();
    if (!port.ok()) return port.status();
    if (!lease_id.ok()) return lease_id.status();
    if (!ttl.ok()) return ttl.status();
    if (!version.ok()) return version.status();
    if (!degraded.ok()) return degraded.status();
    if (!local_fallback.ok()) return local_fallback.status();
    if (!prefix_affinity_bool.ok()) return prefix_affinity_bool.status();
    if (!prefix_affinity.ok()) return prefix_affinity.status();
    if (!token_pressure.ok()) return token_pressure.status();

    PickResult result;
    result.backend_id = std::move(backend_id.value());
    result.endpoint = std::move(endpoint.value());
    result.host = std::move(host.value());
    result.port = static_cast<std::uint16_t>(port.value());
    result.lease_id = std::move(lease_id.value());
    result.lease_ttl = std::chrono::milliseconds(ttl.value());
    result.policy_version = version.value();
    result.degraded = degraded.value();
    result.local_fallback = local_fallback.value();
    result.prefix_cache_affinity = prefix_affinity_bool.value();
    // A peer that predates prefix_affinity only sends the bool; promote a true
    // bool to a full hit so the proxy still logs/forwards something sensible.
    if (object.value().contains("prefix_affinity")) {
        result.prefix_affinity = prefix_affinity.value();
    } else {
        result.prefix_affinity = result.prefix_cache_affinity ? 1.0 : 0.0;
    }
    result.token_pressure = token_pressure.value();
    return result;
}

std::string encodeCompletionReport(const CompletionReport& report) {
    Value::Object object;
    object.emplace("lease_id", Value(report.lease_id));
    object.emplace("success", Value(report.success));
    if (report.ttft_ms.has_value()) {
        object.emplace("ttft_ms", Value(static_cast<std::int64_t>(*report.ttft_ms)));
    }
    object.emplace("error_type", Value(report.error_type));
    return infergate::json::stringify(Value(std::move(object)));
}

Result<CompletionReport> decodeCompletionReport(std::string_view payload) {
    auto object = parseObjectPayload(payload, "CompletionReport");
    if (!object.ok()) return object.status();
    auto lease_id = requireString(object.value(), "lease_id");
    if (!lease_id.ok()) return lease_id.status();
    const auto success_iterator = object.value().find("success");
    if (success_iterator == object.value().end() || !success_iterator->second.isBool()) {
        return invalid("success must be a boolean");
    }
    CompletionReport report;
    report.lease_id = std::move(lease_id.value());
    report.success = success_iterator->second.asBool();
    if (const auto iterator = object.value().find("ttft_ms");
        iterator != object.value().end()) {
        if (!iterator->second.isNumber() || iterator->second.asNumber() < 0.0 ||
            std::floor(iterator->second.asNumber()) != iterator->second.asNumber()) {
            return invalid("ttft_ms must be a non-negative integer");
        }
        report.ttft_ms = static_cast<std::uint64_t>(iterator->second.asNumber());
    }
    if (const auto iterator = object.value().find("error_type");
        iterator != object.value().end()) {
        if (!iterator->second.isString()) {
            return invalid("error_type must be a string");
        }
        report.error_type = iterator->second.asString();
    }
    return report;
}

std::string encodePrefixBlocksReport(const PrefixBlocksReport& report) {
    Value::Object object;
    object.emplace("backend_id", Value(report.backend_id));
    Value::Array blocks;
    blocks.reserve(report.blocks.size());
    for (const auto hash : report.blocks) {
        blocks.emplace_back(encodeBlockHash(hash));
    }
    object.emplace("blocks", Value(std::move(blocks)));
    return infergate::json::stringify(Value(std::move(object)));
}

Result<PrefixBlocksReport> decodePrefixBlocksReport(std::string_view payload) {
    auto object = parseObjectPayload(payload, "PrefixBlocksReport");
    if (!object.ok()) return object.status();
    auto backend_id = requireString(object.value(), "backend_id");
    if (!backend_id.ok()) return backend_id.status();
    const auto blocks_iterator = object.value().find("blocks");
    if (blocks_iterator == object.value().end() || !blocks_iterator->second.isArray()) {
        return invalid("blocks must be an array");
    }
    PrefixBlocksReport report;
    report.backend_id = std::move(backend_id.value());
    for (const auto& item : blocks_iterator->second.asArray()) {
        if (!item.isString()) {
            return invalid("blocks entries must be strings");
        }
        auto hash = decodeBlockHash(item.asString());
        if (!hash.ok()) return hash.status();
        report.blocks.push_back(hash.value());
    }
    if (report.blocks.size() > 1000000U) {
        return invalid("blocks has too many entries");
    }
    return report;
}

std::string encodePrefixBlocksResult(const PrefixBlocksResult& result) {
    Value::Object object;
    object.emplace("backend_id", Value(result.backend_id));
    object.emplace("forgotten", Value(static_cast<std::int64_t>(result.forgotten)));
    object.emplace("remembered", Value(static_cast<std::int64_t>(result.remembered)));
    object.emplace("remaining", Value(static_cast<std::int64_t>(result.remaining)));
    return infergate::json::stringify(Value(std::move(object)));
}

Result<PrefixBlocksResult> decodePrefixBlocksResult(std::string_view payload) {
    auto object = parseObjectPayload(payload, "PrefixBlocksResult");
    if (!object.ok()) return object.status();
    auto backend_id = requireString(object.value(), "backend_id");
    if (!backend_id.ok()) return backend_id.status();
    auto forgotten = requireUnsigned(object.value(), "forgotten", 0U, 1000000000U);
    if (!forgotten.ok()) return forgotten.status();
    auto remembered = requireUnsigned(object.value(), "remembered", 0U, 1000000000U);
    if (!remembered.ok()) return remembered.status();
    auto remaining = requireUnsigned(object.value(), "remaining", 0U, 1000000000U);
    if (!remaining.ok()) return remaining.status();
    PrefixBlocksResult result;
    result.backend_id = std::move(backend_id.value());
    result.forgotten = static_cast<std::size_t>(forgotten.value());
    result.remembered = static_cast<std::size_t>(remembered.value());
    result.remaining = static_cast<std::size_t>(remaining.value());
    return result;
}

std::string encodeBackendTelemetryReport(const BackendTelemetryReport& report) {
    Value::Object object;
    object.emplace("backend_id", Value(report.backend_id));
    if (report.queue_depth.has_value()) {
        object.emplace("queue_depth", Value(static_cast<std::int64_t>(*report.queue_depth)));
    }
    if (report.kv_cache_used_tokens.has_value()) {
        object.emplace("kv_cache_used_tokens",
                       Value(static_cast<std::int64_t>(*report.kv_cache_used_tokens)));
    }
    if (report.cached_prefixes.has_value()) {
        Value::Array prefixes;
        for (const auto& prefix : *report.cached_prefixes) prefixes.emplace_back(prefix);
        object.emplace("cached_prefixes", Value(std::move(prefixes)));
    }
    return infergate::json::stringify(Value(std::move(object)));
}

Result<BackendTelemetryReport> decodeBackendTelemetryReport(std::string_view payload) {
    auto object = parseObjectPayload(payload, "BackendTelemetryReport");
    if (!object.ok()) return object.status();
    auto backend_id = requireString(object.value(), "backend_id");
    if (!backend_id.ok()) return backend_id.status();
    BackendTelemetryReport report;
    report.backend_id = std::move(backend_id.value());
    if (object.value().contains("queue_depth")) {
        auto value = requireUnsigned(object.value(), "queue_depth", 0U, 100000000U);
        if (!value.ok()) return value.status();
        report.queue_depth = static_cast<std::size_t>(value.value());
    }
    if (object.value().contains("kv_cache_used_tokens")) {
        auto value =
            requireUnsigned(object.value(), "kv_cache_used_tokens", 0U, 100000000000ULL);
        if (!value.ok()) return value.status();
        report.kv_cache_used_tokens = static_cast<std::size_t>(value.value());
    }
    if (object.value().contains("cached_prefixes")) {
        auto prefixes = optionalStringArray(object.value(), "cached_prefixes");
        if (!prefixes.ok()) return prefixes.status();
        report.cached_prefixes = std::move(prefixes.value());
    }
    return report;
}

std::string encodeBackendSnapshot(const BackendSnapshot& snapshot) {
    Value::Array backends;
    for (const auto& backend : snapshot.backends) {
        backends.push_back(json_detail::backendToJson(backend));
    }
    Value::Object object;
    object.emplace("version", Value(static_cast<std::int64_t>(snapshot.version)));
    object.emplace("backends", Value(std::move(backends)));
    return infergate::json::stringify(Value(std::move(object)));
}

Result<BackendSnapshot> decodeBackendSnapshot(std::string_view payload) {
    auto object = parseObjectPayload(payload, "BackendSnapshot");
    if (!object.ok()) return object.status();
    auto version =
        requireUnsigned(object.value(), "version", 0U, static_cast<std::uint64_t>(1ULL << 53U));
    if (!version.ok()) return version.status();
    auto backends_field = requireField(object.value(), "backends");
    if (!backends_field.ok()) return backends_field.status();
    if (!backends_field.value()->isArray()) {
        return invalid("backends must be an array");
    }
    BackendSnapshot snapshot;
    snapshot.version = version.value();
    for (const auto& item : backends_field.value()->asArray()) {
        auto backend = json_detail::parseBackend(item);
        if (!backend.ok()) return backend.status();
        snapshot.backends.push_back(std::move(backend.value()));
    }
    return snapshot;
}

}  // namespace infergate::scheduler
