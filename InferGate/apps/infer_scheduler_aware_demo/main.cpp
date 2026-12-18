#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "infergate/scheduler/scheduler_core.h"

namespace {

infergate::scheduler::BackendInfo backend(std::string id, std::uint16_t port,
                                          std::size_t kv_used) {
    infergate::scheduler::BackendInfo value;
    value.backend_id = std::move(id);
    value.host = "127.0.0.1";
    value.port = port;
    value.models = {"demo-model"};
    value.capacity = 8U;
    value.ewma_ttft_ms = 100.0;
    value.capabilities.max_context_tokens = 8192U;
    value.capabilities.max_output_tokens = 2048U;
    value.kv_cache_capacity_tokens = 10000U;
    value.kv_cache_used_tokens = kv_used;
    return value;
}

// Stand-in for openai::prefixCacheBlocks: a three-block hash chain where block
// i depends on block i-1, so a shared 2-block prefix produces the same first
// two hashes and only the last hash differs.
std::vector<std::uint64_t> chain(std::uint64_t seed, std::uint64_t tail) {
    const std::uint64_t a = seed * 1099511628211ULL;
    const std::uint64_t b = (a ^ 0x5851f42d4c957f2dULL) * 1099511628211ULL;
    return {a, b, (b ^ tail) * 1099511628211ULL};
}

}  // namespace

int main() {
    using namespace infergate::scheduler;
    SchedulerCore core;
    // Two backends with identical pressure; the only differentiator is learned
    // prefix affinity. Tie-break on backend_id would otherwise always pick
    // "alpha", so we name the one we expect to win "alpha" on purpose.
    auto alpha = backend("alpha", 9001, 1000U);
    auto beta = backend("beta", 9002, 1000U);
    if (!core.replaceBackends({alpha, beta}).ok()) {
        return EXIT_FAILURE;
    }

    // --- Turn 1: cold cache. No backend holds anything; tie -> alpha by id.
    PickRequest turn1{"demo-model", "turn-1"};
    turn1.estimated_input_tokens = 1000U;
    turn1.max_output_tokens = 256U;
    turn1.requires_streaming = true;
    turn1.prefix_blocks = chain(1U, 11U);
    auto first = core.pickEndpoint(turn1);
    if (!first.ok()) return EXIT_FAILURE;
    std::cout << "turn1 backend=" << first.value().backend_id
              << " affinity=" << first.value().prefix_affinity
              << " (cold, tie-break on id)\n";
    CompletionReport done1;
    done1.lease_id = first.value().lease_id;
    done1.success = true;
    done1.ttft_ms = 120U;
    (void)core.completeLease(done1);

    // --- Turn 2: same conversation, one more message. First two blocks match
    // what alpha just served, so alpha is preferred 2/3 over beta.
    PickRequest turn2{"demo-model", "turn-2"};
    turn2.estimated_input_tokens = 1200U;
    turn2.max_output_tokens = 256U;
    turn2.prefix_blocks = chain(1U, 22U);
    auto second = core.pickEndpoint(turn2);
    if (!second.ok()) return EXIT_FAILURE;
    std::cout << "turn2 backend=" << second.value().backend_id
              << " affinity=" << second.value().prefix_affinity
              << " (learned from turn1)\n";
    CompletionReport done2;
    done2.lease_id = second.value().lease_id;
    done2.success = true;
    done2.ttft_ms = 80U;
    (void)core.completeLease(done2);

    // --- Turn 3: unrelated conversation. No block matches either backend, so
    // affinity is 0 for both and the score falls back to pressure/TTFT. alpha
    // has served twice (EWMA TTFT blended from 100 toward 120 then 80), beta is
    // untouched at 100; whichever has the lower score wins on its own merits.
    PickRequest turn3{"demo-model", "turn-3"};
    turn3.estimated_input_tokens = 500U;
    turn3.max_output_tokens = 128U;
    turn3.prefix_blocks = chain(7U, 33U);
    auto third = core.pickEndpoint(turn3);
    if (!third.ok()) return EXIT_FAILURE;
    std::cout << "turn3 backend=" << third.value().backend_id
              << " affinity=" << third.value().prefix_affinity
              << " (unrelated prompt)\n";
    CompletionReport done3;
    done3.lease_id = third.value().lease_id;
    done3.success = true;
    (void)core.completeLease(done3);

    // --- Legacy static path still works and is reported as a full hit.
    auto hot = backend("hot-prefix", 9003, 3000U);
    hot.cached_prefixes = {"system-v1"};
    // Re-registering with three backends keeps alpha/beta LRU contents.
    (void)core.replaceBackends({alpha, beta, hot});
    PickRequest legacy{"demo-model", "legacy"};
    legacy.estimated_input_tokens = 1000U;
    legacy.max_output_tokens = 256U;
    legacy.prefix_cache_key = "system-v1";
    auto fourth = core.pickEndpoint(legacy);
    if (!fourth.ok()) return EXIT_FAILURE;
    std::cout << "legacy backend=" << fourth.value().backend_id
              << " affinity=" << fourth.value().prefix_affinity
              << " (static cached_prefixes, bool="
              << (fourth.value().prefix_cache_affinity ? "true" : "false") << ")\n";
    return EXIT_SUCCESS;
}
