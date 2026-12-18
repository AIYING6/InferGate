#include <chrono>
#include <cstdlib>
#include <fstream>
#include <string>

#include "infergate/scheduler/scheduler_types.h"
#include "test_support.h"

int main() {
    using namespace infergate::scheduler;

    PickRequest request{"demo-model", "req-1"};
    request.estimated_input_tokens = 512U;
    request.max_output_tokens = 128U;
    request.requires_streaming = true;
    request.prefix_cache_key = "prefix-a";
    auto decoded_request = decodePickRequest(encodePickRequest(request));
    INFERGATE_CHECK(decoded_request.ok());
    INFERGATE_CHECK(decoded_request.value().model == "demo-model");
    INFERGATE_CHECK(decoded_request.value().request_id == "req-1");
    INFERGATE_CHECK(decoded_request.value().estimated_input_tokens == 512U);
    INFERGATE_CHECK(decoded_request.value().max_output_tokens == 128U);
    INFERGATE_CHECK(decoded_request.value().requires_streaming);
    INFERGATE_CHECK(decoded_request.value().prefix_cache_key == "prefix-a");

    // ---- prefix_blocks travel as 16-hex strings (JSON numbers lose bits) --
    PickRequest chained{"demo-model", "req-chain"};
    chained.prefix_blocks = {0x0123456789abcdefULL, 0ULL, 0xffffffffffffffffULL};
    auto decoded_chain = decodePickRequest(encodePickRequest(chained));
    INFERGATE_CHECK(decoded_chain.ok());
    INFERGATE_CHECK(decoded_chain.value().prefix_blocks == chained.prefix_blocks);
    INFERGATE_CHECK(encodePickRequest(chained).find("0123456789abcdef") != std::string::npos);
    INFERGATE_CHECK(encodePickRequest(chained).find("ffffffffffffffff") != std::string::npos);
    INFERGATE_CHECK(encodePickRequest(chained).find("0000000000000000") != std::string::npos);
    // Omitted on the wire when empty; malformed entries are rejected.
    INFERGATE_CHECK(encodePickRequest(request).find("prefix_blocks") == std::string::npos);
    INFERGATE_CHECK(!decodePickRequest(
                         R"({"model":"m","request_id":"r","prefix_blocks":["zz"]})")
                        .ok());
    INFERGATE_CHECK(!decodePickRequest(
                         R"({"model":"m","request_id":"r","prefix_blocks":[1,2]})")
                        .ok());
    INFERGATE_CHECK(!decodePickRequest(
                         R"({"model":"m","request_id":"r","prefix_blocks":"abc"})")
                        .ok());
    INFERGATE_CHECK(decodePickRequest(
                         R"({"model":"m","request_id":"r","prefix_blocks":[]})")
                        .value()
                        .prefix_blocks
                        .empty());

    PickResult pick;
    pick.backend_id = "backend-a";
    pick.host = "127.0.0.1";
    pick.port = 9001;
    pick.endpoint = "127.0.0.1:9001";
    pick.lease_id = "lease-1";
    pick.lease_ttl = std::chrono::milliseconds(1500);
    pick.policy_version = 7;
    pick.degraded = true;
    pick.local_fallback = true;
    pick.prefix_cache_affinity = true;
    pick.prefix_affinity = 0.6667;
    pick.token_pressure = 0.42;
    auto decoded_pick = decodePickResult(encodePickResult(pick));
    INFERGATE_CHECK(decoded_pick.ok());
    INFERGATE_CHECK(decoded_pick.value().backend_id == pick.backend_id);
    INFERGATE_CHECK(decoded_pick.value().endpoint == pick.endpoint);
    INFERGATE_CHECK(decoded_pick.value().lease_ttl == pick.lease_ttl);
    INFERGATE_CHECK(decoded_pick.value().degraded);
    INFERGATE_CHECK(decoded_pick.value().local_fallback);
    INFERGATE_CHECK(decoded_pick.value().prefix_cache_affinity);
    INFERGATE_CHECK(decoded_pick.value().prefix_affinity > 0.66);
    INFERGATE_CHECK(decoded_pick.value().prefix_affinity < 0.67);
    INFERGATE_CHECK(decoded_pick.value().token_pressure > 0.41);
    // A peer that predates the numeric field only sends the bool: promote it.
    auto legacy_pick = decodePickResult(
        R"({"backend_id":"b","endpoint":"e","host":"h","port":1,"lease_id":"l","lease_ttl_ms":1,"policy_version":1,"prefix_cache_affinity":true})");
    INFERGATE_CHECK(legacy_pick.ok());
    INFERGATE_CHECK(legacy_pick.value().prefix_affinity == 1.0);
    auto legacy_miss = decodePickResult(
        R"({"backend_id":"b","endpoint":"e","host":"h","port":1,"lease_id":"l","lease_ttl_ms":1,"policy_version":1})");
    INFERGATE_CHECK(legacy_miss.ok());
    INFERGATE_CHECK(legacy_miss.value().prefix_affinity == 0.0);
    INFERGATE_CHECK(!decodePickResult(
                         R"({"backend_id":"b","endpoint":"e","host":"h","port":1,"lease_id":"l","lease_ttl_ms":1,"policy_version":1,"prefix_affinity":1.5})")
                        .ok());

    CompletionReport report;
    report.lease_id = "lease-1";
    report.success = false;
    report.ttft_ms = 321U;
    report.error_type = "backend_timeout";
    auto decoded_report = decodeCompletionReport(encodeCompletionReport(report));
    INFERGATE_CHECK(decoded_report.ok());
    INFERGATE_CHECK(decoded_report.value().ttft_ms == 321U);
    INFERGATE_CHECK(decoded_report.value().error_type == "backend_timeout");

    BackendInfo backend;
    backend.backend_id = "backend-a";
    backend.host = "127.0.0.1";
    backend.port = 9001;
    backend.models = {"demo-model", "other-model"};
    backend.capacity = 4U;
    backend.active_leases = 2U;
    backend.ewma_ttft_ms = 123.5;
    backend.recent_error_rate = 0.1;
    backend.capabilities.max_context_tokens = 32768U;
    backend.capabilities.max_output_tokens = 4096U;
    backend.capabilities.supports_tools = true;
    backend.kv_cache_capacity_tokens = 100000U;
    backend.kv_cache_used_tokens = 12000U;
    backend.cached_prefixes = {"prefix-a"};
    backend.health = HealthState::kDegraded;
    BackendSnapshot snapshot{9U, {backend}};
    auto decoded_snapshot = decodeBackendSnapshot(encodeBackendSnapshot(snapshot));
    INFERGATE_CHECK(decoded_snapshot.ok());
    INFERGATE_CHECK(decoded_snapshot.value().version == 9U);
    INFERGATE_CHECK(decoded_snapshot.value().backends.size() == 1U);
    INFERGATE_CHECK(decoded_snapshot.value().backends[0].health ==
                    HealthState::kDegraded);
    INFERGATE_CHECK(decoded_snapshot.value().backends[0].supportsModel("other-model"));
    INFERGATE_CHECK(decoded_snapshot.value().backends[0].capabilities.max_context_tokens ==
                    32768U);
    INFERGATE_CHECK(decoded_snapshot.value().backends[0].capabilities.supports_tools);
    INFERGATE_CHECK(decoded_snapshot.value().backends[0].hasCachedPrefix("prefix-a"));

    // Hard context eligibility must not be relaxed by a prefix hit -- not by
    // the static config key either. A request whose full demand exceeds
    // max_context_tokens is rejected even when the backend declares the
    // prompt's prefix cached; the discount only applies to KV pressure and
    // the score, never to the capability gate.
    {
        PickRequest over_budget;
        over_budget.model = "demo-model";
        over_budget.estimated_input_tokens = 30000U;  // 0.5 * 30000 would fit
        over_budget.max_output_tokens = 4096U;
        over_budget.prefix_cache_key = "prefix-a";  // declared cached
        INFERGATE_CHECK(!backendEligibleForRequest(backend, over_budget, 0U));
        // Same request without the prefix: also rejected, for the same reason.
        over_budget.prefix_cache_key.clear();
        INFERGATE_CHECK(!backendEligibleForRequest(backend, over_budget, 0U));
        // Just under the limit on face value: eligible regardless of prefix.
        PickRequest fits;
        fits.model = "demo-model";
        fits.estimated_input_tokens = 28000U;
        fits.max_output_tokens = 4096U;
        fits.prefix_cache_key = "prefix-a";
        INFERGATE_CHECK(backendEligibleForRequest(backend, fits, 0U));
        fits.prefix_cache_key.clear();
        INFERGATE_CHECK(backendEligibleForRequest(backend, fits, 0U));
    }

    const std::string config_path = "/tmp/infergate_scheduler_types_test.json";
    {
        std::ofstream output(config_path);
        output << R"({
          "lease_ttl_ms": 2500,
          "backends": [{
            "backend_id": "configured",
            "host": "127.0.0.1",
            "port": 9010,
            "models": ["demo-model"],
            "capacity": 3,
            "max_context_tokens": 16384,
            "max_output_tokens": 2048,
            "supports_streaming": true,
            "supports_tools": false,
            "kv_cache_capacity_tokens": 50000,
            "kv_cache_used_tokens": 10000,
            "cached_prefixes": ["system-v1"],
            "lifecycle": "Ready",
            "health": "Healthy",
            "circuit": "Closed"
          }]
        })";
    }
    auto config = loadSchedulerConfig(config_path);
    INFERGATE_CHECK(config.ok());
    INFERGATE_CHECK(config.value().lease_ttl == std::chrono::milliseconds(2500));
    INFERGATE_CHECK(config.value().backends[0].capacity == 3U);
    INFERGATE_CHECK(config.value().backends[0].capabilities.max_context_tokens == 16384U);
    INFERGATE_CHECK(config.value().backends[0].kv_cache_used_tokens == 10000U);

    auto invalid_state = parseCircuitState("Broken");
    INFERGATE_CHECK(!invalid_state.ok());
    auto invalid_request = decodePickRequest(R"({"model":"demo-model"})");
    INFERGATE_CHECK(!invalid_request.ok());

    // ---- PrefixBlocksReport / PrefixBlocksResult round-trip -------------
    // Blocks travel as 16-hex for the same reason PickRequest's do. Both
    // forget and remember share these two wire types.
    PrefixBlocksReport forget;
    forget.backend_id = "backend-a";
    forget.blocks = {0x0123456789abcdefULL, 0ULL, 0xffffffffffffffffULL};
    auto decoded_forget = decodePrefixBlocksReport(encodePrefixBlocksReport(forget));
    INFERGATE_CHECK(decoded_forget.ok());
    INFERGATE_CHECK(decoded_forget.value().backend_id == "backend-a");
    INFERGATE_CHECK(decoded_forget.value().blocks == forget.blocks);
    const std::string forget_wire = encodePrefixBlocksReport(forget);
    INFERGATE_CHECK(forget_wire.find("0123456789abcdef") != std::string::npos);
    INFERGATE_CHECK(forget_wire.find("ffffffffffffffff") != std::string::npos);
    // Malformed: missing backend_id, non-array blocks, short / non-hex entry.
    INFERGATE_CHECK(!decodePrefixBlocksReport(R"({"blocks":["0123456789abcdef"]})").ok());
    INFERGATE_CHECK(!decodePrefixBlocksReport(R"({"backend_id":"a","blocks":"x"})").ok());
    INFERGATE_CHECK(!decodePrefixBlocksReport(R"({"backend_id":"a","blocks":["abc"]})").ok());
    INFERGATE_CHECK(!decodePrefixBlocksReport(
                         R"({"backend_id":"a","blocks":["0123456789abcdeg"]})")
                        .ok());
    // An empty blocks array is structurally valid on the wire; the core
    // rejects it so a feed adapter cannot "forget nothing" and report success.
    INFERGATE_CHECK(decodePrefixBlocksReport(R"({"backend_id":"a","blocks":[]})")
                        .value()
                        .blocks.empty());

    // Result carries both counters so one wire type serves both operations;
    // the one that does not apply is left at 0.
    PrefixBlocksResult forget_result;
    forget_result.backend_id = "backend-a";
    forget_result.forgotten = 2U;
    forget_result.remaining = 5U;
    auto decoded_forget_result =
        decodePrefixBlocksResult(encodePrefixBlocksResult(forget_result));
    INFERGATE_CHECK(decoded_forget_result.ok());
    INFERGATE_CHECK(decoded_forget_result.value().backend_id == "backend-a");
    INFERGATE_CHECK(decoded_forget_result.value().forgotten == 2U);
    INFERGATE_CHECK(decoded_forget_result.value().remembered == 0U);
    INFERGATE_CHECK(decoded_forget_result.value().remaining == 5U);

    PrefixBlocksResult remember_result;
    remember_result.backend_id = "backend-b";
    remember_result.remembered = 7U;
    remember_result.remaining = 7U;
    auto decoded_remember_result =
        decodePrefixBlocksResult(encodePrefixBlocksResult(remember_result));
    INFERGATE_CHECK(decoded_remember_result.ok());
    INFERGATE_CHECK(decoded_remember_result.value().backend_id == "backend-b");
    INFERGATE_CHECK(decoded_remember_result.value().forgotten == 0U);
    INFERGATE_CHECK(decoded_remember_result.value().remembered == 7U);
    INFERGATE_CHECK(decoded_remember_result.value().remaining == 7U);
    // A reply missing "remembered" is rejected: both counters are mandatory
    // so an old scheduler cannot silently answer a new proxy with a partial
    // result.
    INFERGATE_CHECK(!decodePrefixBlocksResult(R"({"backend_id":"a","forgotten":1,"remaining":3})").ok());
    INFERGATE_CHECK(!decodePrefixBlocksResult(R"({"backend_id":"a","remembered":1,"remaining":3})").ok());
    INFERGATE_CHECK(!decodePrefixBlocksResult(R"({"backend_id":"a","forgotten":-1,"remembered":0})").ok());
    INFERGATE_CHECK(!decodePrefixBlocksResult(R"({"backend_id":"a","remembered":-1,"forgotten":0})").ok());
    INFERGATE_CHECK(!decodePrefixBlocksResult(R"({"backend_id":"a"})").ok());
    return EXIT_SUCCESS;
}
