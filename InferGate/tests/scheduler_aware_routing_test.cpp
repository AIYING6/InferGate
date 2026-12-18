#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "infergate/scheduler/scheduler_core.h"
#include "test_support.h"

namespace {

infergate::scheduler::BackendInfo makeBackend(std::string id,
                                               std::uint16_t port) {
    infergate::scheduler::BackendInfo backend;
    backend.backend_id = std::move(id);
    backend.host = "127.0.0.1";
    backend.port = port;
    backend.models = {"demo-model"};
    backend.capacity = 8U;
    backend.ewma_ttft_ms = 100.0;
    backend.capabilities.max_context_tokens = 8192U;
    backend.capabilities.max_output_tokens = 2048U;
    backend.capabilities.supports_streaming = true;
    backend.kv_cache_capacity_tokens = 10000U;
    return backend;
}

double errorRateOf(const infergate::scheduler::SchedulerCore& core,
                   const std::string& backend_id) {
    const auto snapshot = core.snapshot();
    for (const auto& backend : snapshot->backends) {
        if (backend.backend_id == backend_id) {
            return backend.recent_error_rate;
        }
    }
    return -1.0;
}

}  // namespace

int main() {
    using namespace infergate::scheduler;

    SchedulerCore core(std::chrono::milliseconds(500));
    auto hot = makeBackend("hot-prefix", 9101);
    hot.cached_prefixes = {"system-prompt-v1"};
    hot.kv_cache_used_tokens = 3000U;

    auto cold = makeBackend("cold-prefix", 9102);
    cold.kv_cache_used_tokens = 1000U;

    INFERGATE_CHECK(core.replaceBackends({hot, cold}).ok());

    PickRequest prefix_request;
    prefix_request.model = "demo-model";
    prefix_request.request_id = "req-prefix";
    prefix_request.estimated_input_tokens = 1000U;
    prefix_request.max_output_tokens = 256U;
    prefix_request.requires_streaming = true;
    prefix_request.prefix_cache_key = "system-prompt-v1";

    auto prefix_pick = core.pickEndpoint(prefix_request);
    INFERGATE_CHECK(prefix_pick.ok());
    INFERGATE_CHECK(prefix_pick.value().backend_id == "hot-prefix");
    INFERGATE_CHECK(prefix_pick.value().prefix_cache_affinity);
    // The reported pressure uses the effective KV demand: the prefix hit
    // halves the input contribution (1000*0.5 + 256), so
    // (3000 + 500 + 256) / 10000 = 0.3756.
    INFERGATE_CHECK(prefix_pick.value().token_pressure > 0.35);
    INFERGATE_CHECK(prefix_pick.value().token_pressure < 0.4);

    CompletionReport done;
    done.lease_id = prefix_pick.value().lease_id;
    done.success = true;
    INFERGATE_CHECK(core.completeLease(done).ok());

    // Without prefix affinity, lower projected KV pressure wins.
    PickRequest pressure_request;
    pressure_request.model = "demo-model";
    pressure_request.request_id = "req-pressure";
    pressure_request.estimated_input_tokens = 500U;
    pressure_request.max_output_tokens = 128U;
    auto pressure_pick = core.pickEndpoint(pressure_request);
    INFERGATE_CHECK(pressure_pick.ok());
    INFERGATE_CHECK(pressure_pick.value().backend_id == "cold-prefix");
    done.lease_id = pressure_pick.value().lease_id;
    INFERGATE_CHECK(core.completeLease(done).ok());

    // Capability filtering: only tool-capable backend may receive tool requests.
    auto basic = makeBackend("basic", 9201);
    auto tools = makeBackend("tools", 9202);
    tools.capabilities.supports_tools = true;
    INFERGATE_CHECK(core.replaceBackends({basic, tools}).ok());

    PickRequest tool_request;
    tool_request.model = "demo-model";
    tool_request.request_id = "req-tools";
    tool_request.estimated_input_tokens = 256U;
    tool_request.max_output_tokens = 128U;
    tool_request.requires_tools = true;
    auto tool_pick = core.pickEndpoint(tool_request);
    INFERGATE_CHECK(tool_pick.ok());
    INFERGATE_CHECK(tool_pick.value().backend_id == "tools");
    done.lease_id = tool_pick.value().lease_id;
    INFERGATE_CHECK(core.completeLease(done).ok());

    // Context limit must be a hard filter, not merely a score penalty.
    auto small = makeBackend("small-context", 9301);
    small.capabilities.max_context_tokens = 2048U;
    small.capabilities.max_output_tokens = 512U;
    auto large = makeBackend("large-context", 9302);
    large.capabilities.max_context_tokens = 16384U;
    large.capabilities.max_output_tokens = 4096U;
    INFERGATE_CHECK(core.replaceBackends({small, large}).ok());

    PickRequest long_request;
    long_request.model = "demo-model";
    long_request.request_id = "req-long";
    long_request.estimated_input_tokens = 3000U;
    long_request.max_output_tokens = 1000U;
    auto long_pick = core.pickEndpoint(long_request);
    INFERGATE_CHECK(long_pick.ok());
    INFERGATE_CHECK(long_pick.value().backend_id == "large-context");

    // A cached prefix discounts the *compute* charged for the resident input
    // tokens (that is what effectiveKvDemandTokens prices), but it does not
    // shrink the context window the model needs: the engine still allocates
    // KV slots for every prompt position, cached or not. So a request whose
    // face-value demand exceeds `small`'s context must stay ineligible for
    // `small` even when `small` declares the prefix cached -- otherwise the
    // scheduler hands the engine a request it can only reject.
    small.cached_prefixes = {"system-prompt-v1"};
    INFERGATE_CHECK(core.replaceBackends({small, large}).ok());
    PickRequest prefixed_request;
    prefixed_request.model = "demo-model";
    prefixed_request.request_id = "req-prefixed";
    prefixed_request.estimated_input_tokens = 2500U;
    prefixed_request.max_output_tokens = 512U;
    prefixed_request.prefix_cache_key = "system-prompt-v1";
    INFERGATE_CHECK(effectiveKvDemandTokens(small, prefixed_request) == 1762U);
    INFERGATE_CHECK(effectiveKvDemandTokens(large, prefixed_request) == 3012U);
    INFERGATE_CHECK(!backendEligibleForRequest(small, prefixed_request, 0U));
    INFERGATE_CHECK(backendEligibleForRequest(large, prefixed_request, 0U));
    auto prefixed_pick = core.pickEndpoint(prefixed_request);
    INFERGATE_CHECK(prefixed_pick.ok());
    INFERGATE_CHECK(prefixed_pick.value().backend_id == "large-context");
    // `large` does not declare the prefix, so no affinity is claimed.
    INFERGATE_CHECK(!prefixed_pick.value().prefix_cache_affinity);
    CompletionReport prefixed_done;
    prefixed_done.lease_id = prefixed_pick.value().lease_id;
    prefixed_done.success = true;
    INFERGATE_CHECK(core.completeLease(prefixed_done).ok());

    // Inside the context limit the static prefix still steers: same shape,
    // but 1500+512 fits `small` on face value, so the declared cache wins.
    PickRequest fitting_prefixed;
    fitting_prefixed.model = "demo-model";
    fitting_prefixed.request_id = "req-fitting-prefixed";
    fitting_prefixed.estimated_input_tokens = 1500U;
    fitting_prefixed.max_output_tokens = 512U;
    fitting_prefixed.prefix_cache_key = "system-prompt-v1";
    INFERGATE_CHECK(backendEligibleForRequest(small, fitting_prefixed, 0U));
    auto fitting_pick = core.pickEndpoint(fitting_prefixed);
    INFERGATE_CHECK(fitting_pick.ok());
    INFERGATE_CHECK(fitting_pick.value().backend_id == "small-context");
    INFERGATE_CHECK(fitting_pick.value().prefix_cache_affinity);
    CompletionReport fitting_done;
    fitting_done.lease_id = fitting_pick.value().lease_id;
    fitting_done.success = true;
    INFERGATE_CHECK(core.completeLease(fitting_done).ok());

    // ---- Learned block-hash affinity (estimated mode) ---------------------
    // Two identical backends. Nothing is statically cached, so the legacy
    // prefix_cache_key path is blind. The scheduler must learn from completed
    // requests and steer a follow-up turn to the backend that served the
    // previous one.
    auto learn_a = makeBackend("learn-a", 9501);
    auto learn_b = makeBackend("learn-b", 9502);
    INFERGATE_CHECK(core.replaceBackends({learn_a, learn_b}).ok());

    // Turn 1: three-block chain. Cold -> tie-break on id -> learn-a.
    PickRequest turn1;
    turn1.model = "demo-model";
    turn1.request_id = "req-turn-1";
    turn1.estimated_input_tokens = 1000U;
    turn1.max_output_tokens = 256U;
    turn1.prefix_blocks = {0x1111ULL, 0x2222ULL, 0x3333ULL};
    auto turn1_pick = core.pickEndpoint(turn1);
    INFERGATE_CHECK(turn1_pick.ok());
    INFERGATE_CHECK(turn1_pick.value().backend_id == "learn-a");
    INFERGATE_CHECK(turn1_pick.value().prefix_affinity == 0.0);
    INFERGATE_CHECK(!turn1_pick.value().prefix_cache_affinity);
    CompletionReport turn1_done;
    turn1_done.lease_id = turn1_pick.value().lease_id;
    turn1_done.success = true;
    INFERGATE_CHECK(core.completeLease(turn1_done).ok());

    // Turn 2: same first two blocks, different third. learn-a holds 2/3.
    PickRequest turn2;
    turn2.model = "demo-model";
    turn2.request_id = "req-turn-2";
    turn2.estimated_input_tokens = 1200U;
    turn2.max_output_tokens = 256U;
    turn2.prefix_blocks = {0x1111ULL, 0x2222ULL, 0x4444ULL};
    auto turn2_pick = core.pickEndpoint(turn2);
    INFERGATE_CHECK(turn2_pick.ok());
    INFERGATE_CHECK(turn2_pick.value().backend_id == "learn-a");
    INFERGATE_CHECK(turn2_pick.value().prefix_affinity > 0.66);
    INFERGATE_CHECK(turn2_pick.value().prefix_affinity < 0.67);
    INFERGATE_CHECK(turn2_pick.value().prefix_cache_affinity);
    CompletionReport turn2_done;
    turn2_done.lease_id = turn2_pick.value().lease_id;
    turn2_done.success = true;
    INFERGATE_CHECK(core.completeLease(turn2_done).ok());

    // Turn 3: first block differs. Sequential scan stops at block 0 -> 0.
    PickRequest turn3;
    turn3.model = "demo-model";
    turn3.request_id = "req-turn-3";
    turn3.estimated_input_tokens = 1000U;
    turn3.max_output_tokens = 256U;
    turn3.prefix_blocks = {0x9999ULL, 0x2222ULL, 0x4444ULL};
    auto turn3_pick = core.pickEndpoint(turn3);
    INFERGATE_CHECK(turn3_pick.ok());
    INFERGATE_CHECK(turn3_pick.value().prefix_affinity == 0.0);

    // Failed completion must not teach the LRU.
    PickRequest failed_turn;
    failed_turn.model = "demo-model";
    failed_turn.request_id = "req-failed";
    failed_turn.estimated_input_tokens = 1000U;
    failed_turn.max_output_tokens = 256U;
    failed_turn.prefix_blocks = {0xAAAAULL, 0xBBBBULL};
    auto failed_pick = core.pickEndpoint(failed_turn);
    INFERGATE_CHECK(failed_pick.ok());
    CompletionReport failed_done;
    failed_done.lease_id = failed_pick.value().lease_id;
    failed_done.success = false;
    INFERGATE_CHECK(core.completeLease(failed_done).ok());
    PickRequest probe_failed;
    probe_failed.model = "demo-model";
    probe_failed.request_id = "req-probe-failed";
    probe_failed.estimated_input_tokens = 1000U;
    probe_failed.max_output_tokens = 256U;
    probe_failed.prefix_blocks = {0xAAAAULL, 0xBBBBULL};
    auto probe_pick = core.pickEndpoint(probe_failed);
    INFERGATE_CHECK(probe_pick.ok());
    INFERGATE_CHECK(probe_pick.value().prefix_affinity == 0.0);

    // Health-neutral completions are reported with success=true so they do not
    // charge the error-rate EWMA, but none of them proves the engine finished
    // prefill: the three client-side terminations may never have been
    // dispatched, and backend_rejected (a request-side 4xx) returns from
    // validation before prefill. None may teach the LRU.
    for (const char* error_type : {"client_cancelled", "slow_client",
                                   "request_terminated", "backend_rejected"}) {
        PickRequest cancelled;
        cancelled.model = "demo-model";
        cancelled.request_id = std::string("req-") + error_type;
        cancelled.estimated_input_tokens = 1000U;
        cancelled.max_output_tokens = 256U;
        cancelled.prefix_blocks = {0xEE00ULL + static_cast<std::uint64_t>(error_type[0]),
                                   0xEE01ULL + static_cast<std::uint64_t>(error_type[0])};
        auto cancelled_pick = core.pickEndpoint(cancelled);
        INFERGATE_CHECK(cancelled_pick.ok());
        const std::string picked_backend = cancelled_pick.value().backend_id;
        const double error_rate_before = errorRateOf(core, picked_backend);
        CompletionReport cancelled_done;
        cancelled_done.lease_id = cancelled_pick.value().lease_id;
        cancelled_done.success = true;  // neutral for health, as the proxy sends it
        cancelled_done.error_type = error_type;
        INFERGATE_CHECK(core.completeLease(cancelled_done).ok());
        // Health neutral: the EWMA on that backend must not have moved toward
        // failure (success=true moves it toward 0).
        INFERGATE_CHECK(errorRateOf(core, picked_backend) <=
                        error_rate_before + 1e-9);
        // But the chain must not have been learned.
        PickRequest probe_cancelled;
        probe_cancelled.model = "demo-model";
        probe_cancelled.request_id = std::string("req-probe-") + error_type;
        probe_cancelled.estimated_input_tokens = 1000U;
        probe_cancelled.max_output_tokens = 256U;
        probe_cancelled.prefix_blocks = cancelled.prefix_blocks;
        auto probe_cancelled_pick = core.pickEndpoint(probe_cancelled);
        INFERGATE_CHECK(probe_cancelled_pick.ok());
        INFERGATE_CHECK(probe_cancelled_pick.value().prefix_affinity == 0.0);
        CompletionReport probe_done;
        probe_done.lease_id = probe_cancelled_pick.value().lease_id;
        probe_done.success = true;
        INFERGATE_CHECK(core.completeLease(probe_done).ok());
    }

    // A genuine 2xx completion -- success=true, no error_type -- is the one
    // outcome that proves prefill, and it still learns.
    PickRequest succeeded;
    succeeded.model = "demo-model";
    succeeded.request_id = "req-success";
    succeeded.estimated_input_tokens = 1000U;
    succeeded.max_output_tokens = 256U;
    succeeded.prefix_blocks = {0xEF00ULL, 0xEF01ULL};
    auto noted_pick = core.pickEndpoint(succeeded);
    INFERGATE_CHECK(noted_pick.ok());
    CompletionReport noted_done;
    noted_done.lease_id = noted_pick.value().lease_id;
    noted_done.success = true;
    INFERGATE_CHECK(core.completeLease(noted_done).ok());
    PickRequest probe_noted;
    probe_noted.model = "demo-model";
    probe_noted.request_id = "req-probe-success";
    probe_noted.estimated_input_tokens = 1000U;
    probe_noted.max_output_tokens = 256U;
    probe_noted.prefix_blocks = {0xEF00ULL, 0xEF01ULL};
    auto probe_noted_pick = core.pickEndpoint(probe_noted);
    INFERGATE_CHECK(probe_noted_pick.ok());
    INFERGATE_CHECK(probe_noted_pick.value().prefix_affinity > 0.0);
    CompletionReport probe_noted_done;
    probe_noted_done.lease_id = probe_noted_pick.value().lease_id;
    probe_noted_done.success = true;
    INFERGATE_CHECK(core.completeLease(probe_noted_done).ok());

    // Expired lease must not teach the LRU either (TTL is 500ms).
    PickRequest expiring;
    expiring.model = "demo-model";
    expiring.request_id = "req-expiring";
    expiring.estimated_input_tokens = 1000U;
    expiring.max_output_tokens = 256U;
    expiring.prefix_blocks = {0xCCCCULL, 0xDDDDULL};
    auto expiring_pick = core.pickEndpoint(expiring);
    INFERGATE_CHECK(expiring_pick.ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    INFERGATE_CHECK(core.reapExpiredLeases() >= 1U);
    PickRequest probe_expired;
    probe_expired.model = "demo-model";
    probe_expired.request_id = "req-probe-expired";
    probe_expired.estimated_input_tokens = 1000U;
    probe_expired.max_output_tokens = 256U;
    probe_expired.prefix_blocks = {0xCCCCULL, 0xDDDDULL};
    auto probe_expired_pick = core.pickEndpoint(probe_expired);
    INFERGATE_CHECK(probe_expired_pick.ok());
    INFERGATE_CHECK(probe_expired_pick.value().prefix_affinity == 0.0);
    // Leases created before the 600ms sleep (turn3, failed, probe, expiring)
    // were reaped by pickEndpoint's internal reap; completing them now returns
    // kNotFound, which is the correct behaviour. Only the last probe is live.
    CompletionReport cleanup;
    cleanup.lease_id = probe_expired_pick.value().lease_id;
    cleanup.success = true;
    INFERGATE_CHECK(core.completeLease(cleanup).ok());
    cleanup.lease_id = turn3_pick.value().lease_id;
    INFERGATE_CHECK(core.completeLease(cleanup).code() ==
                    nebula::base::StatusCode::kNotFound);

    // ---- Precise-mode correction: forgetPrefixBlocks -----------------------
    // Estimated mode can only evict by LRU age. This is the hook a
    // BlockRemoved feed (or an operator) uses to say "the engine dropped it
    // before you thought it would".
    auto forget_a = makeBackend("forget-a", 9601);
    auto forget_b = makeBackend("forget-b", 9602);
    INFERGATE_CHECK(core.replaceBackends({forget_a, forget_b}).ok());

    // Teach forget-a a three-block chain.
    PickRequest learn_chain;
    learn_chain.model = "demo-model";
    learn_chain.request_id = "req-learn-chain";
    learn_chain.estimated_input_tokens = 600U;
    learn_chain.max_output_tokens = 64U;
    learn_chain.prefix_blocks = {0xF1ULL, 0xF2ULL, 0xF3ULL};
    auto learn_chain_pick = core.pickEndpoint(learn_chain);
    INFERGATE_CHECK(learn_chain_pick.ok());
    INFERGATE_CHECK(learn_chain_pick.value().backend_id == "forget-a");
    CompletionReport learn_chain_done;
    learn_chain_done.lease_id = learn_chain_pick.value().lease_id;
    learn_chain_done.success = true;
    INFERGATE_CHECK(core.completeLease(learn_chain_done).ok());
    auto probe_chain = core.pickEndpoint(learn_chain);
    INFERGATE_CHECK(probe_chain.ok());
    INFERGATE_CHECK(probe_chain.value().backend_id == "forget-a");
    INFERGATE_CHECK(probe_chain.value().prefix_affinity == 1.0);
    learn_chain_done.lease_id = probe_chain.value().lease_id;
    INFERGATE_CHECK(core.completeLease(learn_chain_done).ok());

    // Validation: empty backend / empty blocks / unknown backend.
    INFERGATE_CHECK(core.forgetPrefixBlocks("", {0xF1ULL}).status().code() ==
                    nebula::base::StatusCode::kInvalidArgument);
    INFERGATE_CHECK(core.forgetPrefixBlocks("forget-a", {}).status().code() ==
                    nebula::base::StatusCode::kInvalidArgument);
    INFERGATE_CHECK(core.forgetPrefixBlocks("no-such-backend", {0xF1ULL}).status().code() ==
                    nebula::base::StatusCode::kNotFound);

    // Forgetting a block the backend never held is a no-op that says so.
    auto forget_absent = core.forgetPrefixBlocks("forget-a", {0xDEADULL});
    INFERGATE_CHECK(forget_absent.ok());
    INFERGATE_CHECK(forget_absent.value().backend_id == "forget-a");
    INFERGATE_CHECK(forget_absent.value().forgotten == 0U);
    INFERGATE_CHECK(forget_absent.value().remaining == 3U);

    // Forget the MIDDLE block. Affinity is a contiguous-prefix scan that stops
    // at the first miss, so 2 of 3 blocks resident still reads as 1/3, not 2/3.
    auto forget_middle = core.forgetPrefixBlocks("forget-a", {0xF2ULL});
    INFERGATE_CHECK(forget_middle.ok());
    INFERGATE_CHECK(forget_middle.value().forgotten == 1U);
    INFERGATE_CHECK(forget_middle.value().remaining == 2U);
    auto after_middle = core.pickEndpoint(learn_chain);
    INFERGATE_CHECK(after_middle.ok());
    INFERGATE_CHECK(after_middle.value().prefix_affinity > 0.33);
    INFERGATE_CHECK(after_middle.value().prefix_affinity < 0.34);
    learn_chain_done.lease_id = after_middle.value().lease_id;
    INFERGATE_CHECK(core.completeLease(learn_chain_done).ok());
    // NOTE: that completion re-taught the chain (success path). Forget the
    // whole chain this time and verify affinity collapses to zero.
    auto forget_all = core.forgetPrefixBlocks("forget-a", {0xF1ULL, 0xF2ULL, 0xF3ULL});
    INFERGATE_CHECK(forget_all.ok());
    INFERGATE_CHECK(forget_all.value().forgotten == 3U);
    INFERGATE_CHECK(forget_all.value().remaining == 0U);
    auto after_all = core.pickEndpoint(learn_chain);
    INFERGATE_CHECK(after_all.ok());
    INFERGATE_CHECK(after_all.value().prefix_affinity == 0.0);
    // Clean up the lease without re-teaching.
    CompletionReport after_all_done;
    after_all_done.lease_id = after_all.value().lease_id;
    after_all_done.success = false;
    INFERGATE_CHECK(core.completeLease(after_all_done).ok());

    // Forgetting on forget-b must not touch forget-a's LRU. Teach b, then
    // forget from a, then confirm b still has affinity.
    learn_chain.request_id = "req-learn-b";
    learn_chain.prefix_blocks = {0xB1ULL, 0xB2ULL};
    auto learn_b_pick = core.pickEndpoint(learn_chain);
    INFERGATE_CHECK(learn_b_pick.ok());
    // Tie-break goes to forget-a (lower id); steer by giving a an active
    // lease first so b is less loaded.
    CompletionReport learn_b_done;
    learn_b_done.lease_id = learn_b_pick.value().lease_id;
    learn_b_done.success = true;
    INFERGATE_CHECK(core.completeLease(learn_b_done).ok());
    const std::string taught_to = learn_b_pick.value().backend_id;
    auto other = taught_to == "forget-a" ? "forget-b" : "forget-a";
    auto forget_other = core.forgetPrefixBlocks(other, {0xB1ULL, 0xB2ULL});
    INFERGATE_CHECK(forget_other.ok());
    INFERGATE_CHECK(forget_other.value().forgotten == 0U);  // other never had them
    auto probe_b = core.pickEndpoint(learn_chain);
    INFERGATE_CHECK(probe_b.ok());
    INFERGATE_CHECK(probe_b.value().backend_id == taught_to);
    INFERGATE_CHECK(probe_b.value().prefix_affinity == 1.0);
    learn_b_done.lease_id = probe_b.value().lease_id;
    INFERGATE_CHECK(core.completeLease(learn_b_done).ok());

    // ---- Precise-mode correction: rememberPrefixBlocks --------------------
    // The other direction. Estimated mode only learns from completions it
    // routed; KV the engine holds that this gateway never routed (a peer
    // gateway's traffic, a warmup script) is invisible to it. This is the
    // hook a BlockStored feed (or an operator) uses to say "the engine
    // already has this".
    auto remember_c = makeBackend("remember-c", 9701);
    auto remember_d = makeBackend("remember-d", 9702);
    INFERGATE_CHECK(core.replaceBackends({remember_c, remember_d}).ok());

    // Validation mirrors forget.
    INFERGATE_CHECK(core.rememberPrefixBlocks("", {0xC1ULL}).status().code() ==
                    nebula::base::StatusCode::kInvalidArgument);
    INFERGATE_CHECK(core.rememberPrefixBlocks("remember-c", {}).status().code() ==
                    nebula::base::StatusCode::kInvalidArgument);
    INFERGATE_CHECK(core.rememberPrefixBlocks("no-such-backend", {0xC1ULL}).status().code() ==
                    nebula::base::StatusCode::kNotFound);

    // Cold: neither backend has the chain, so affinity is 0 for both.
    PickRequest remember_probe;
    remember_probe.model = "demo-model";
    remember_probe.request_id = "req-remember-probe";
    remember_probe.estimated_input_tokens = 600U;
    remember_probe.max_output_tokens = 64U;
    remember_probe.prefix_blocks = {0xC1ULL, 0xC2ULL, 0xC3ULL};
    auto before_remember = core.pickEndpoint(remember_probe);
    INFERGATE_CHECK(before_remember.ok());
    INFERGATE_CHECK(before_remember.value().prefix_affinity == 0.0);
    // Clean up the lease without teaching.
    CompletionReport before_remember_done;
    before_remember_done.lease_id = before_remember.value().lease_id;
    before_remember_done.success = false;
    INFERGATE_CHECK(core.completeLease(before_remember_done).ok());

    // Push the chain into remember-d only. All three are new -> remembered=3.
    auto remember_d_result = core.rememberPrefixBlocks("remember-d", {0xC1ULL, 0xC2ULL, 0xC3ULL});
    INFERGATE_CHECK(remember_d_result.ok());
    INFERGATE_CHECK(remember_d_result.value().backend_id == "remember-d");
    INFERGATE_CHECK(remember_d_result.value().remembered == 3U);
    INFERGATE_CHECK(remember_d_result.value().forgotten == 0U);
    INFERGATE_CHECK(remember_d_result.value().remaining == 3U);

    // Now the same probe sees affinity 1.0 on d and routes there, even though
    // this gateway never completed a request for that chain.
    auto after_remember = core.pickEndpoint(remember_probe);
    INFERGATE_CHECK(after_remember.ok());
    INFERGATE_CHECK(after_remember.value().backend_id == "remember-d");
    INFERGATE_CHECK(after_remember.value().prefix_affinity == 1.0);
    CompletionReport after_remember_done;
    after_remember_done.lease_id = after_remember.value().lease_id;
    after_remember_done.success = false;  // do not re-teach; isolate the feed
    INFERGATE_CHECK(core.completeLease(after_remember_done).ok());

    // Replay is idempotent: all blocks already resident -> remembered=0, size
    // unchanged, so a duplicated feed event cannot inflate or evict anything.
    auto remember_replay = core.rememberPrefixBlocks("remember-d", {0xC1ULL, 0xC2ULL, 0xC3ULL});
    INFERGATE_CHECK(remember_replay.ok());
    INFERGATE_CHECK(remember_replay.value().remembered == 0U);
    INFERGATE_CHECK(remember_replay.value().remaining == 3U);

    // Partial: one new block appended to a resident chain -> remembered=1.
    auto remember_partial = core.rememberPrefixBlocks("remember-d", {0xC2ULL, 0xC3ULL, 0xC4ULL});
    INFERGATE_CHECK(remember_partial.ok());
    INFERGATE_CHECK(remember_partial.value().remembered == 1U);
    INFERGATE_CHECK(remember_partial.value().remaining == 4U);

    // remember-c is untouched by a remember aimed at d.
    auto remember_c_probe = core.rememberPrefixBlocks("remember-c", {0xC1ULL});
    INFERGATE_CHECK(remember_c_probe.ok());
    INFERGATE_CHECK(remember_c_probe.value().remembered == 1U);
    INFERGATE_CHECK(remember_c_probe.value().remaining == 1U);

    // forget and remember compose: forget what the feed inserted on BOTH
    // backends (d holds C1..C4, c holds C1), and the next probe is cold.
    auto forget_fed = core.forgetPrefixBlocks("remember-d", {0xC1ULL, 0xC2ULL, 0xC3ULL, 0xC4ULL});
    INFERGATE_CHECK(forget_fed.ok());
    INFERGATE_CHECK(forget_fed.value().forgotten == 4U);
    INFERGATE_CHECK(forget_fed.value().remaining == 0U);
    auto forget_fed_c = core.forgetPrefixBlocks("remember-c", {0xC1ULL});
    INFERGATE_CHECK(forget_fed_c.ok());
    INFERGATE_CHECK(forget_fed_c.value().forgotten == 1U);
    INFERGATE_CHECK(forget_fed_c.value().remaining == 0U);
    auto after_forget_fed = core.pickEndpoint(remember_probe);
    INFERGATE_CHECK(after_forget_fed.ok());
    INFERGATE_CHECK(after_forget_fed.value().prefix_affinity == 0.0);
    CompletionReport after_forget_fed_done;
    after_forget_fed_done.lease_id = after_forget_fed.value().lease_id;
    after_forget_fed_done.success = false;
    INFERGATE_CHECK(core.completeLease(after_forget_fed_done).ok());
    // A remember that pushes the LRU over capacity evicts by age rather than
    // failing; the eviction order itself is covered by prefix_cache_lru_test.

    // ---- Precise-mode reset: clearPrefixBlocks ---------------------------
    // vLLM AllBlocksCleared (sleep level 1 drops every KV block; so does a
    // cache reset). The adapter cannot enumerate the scheduler's LRU, so the
    // clear is a single server-side operation addressed by backend -- and it
    // must not touch any other backend's LRU.
    INFERGATE_CHECK(core.clearPrefixBlocks("").status().code() ==
                    nebula::base::StatusCode::kInvalidArgument);
    INFERGATE_CHECK(core.clearPrefixBlocks("no-such-backend").status().code() ==
                    nebula::base::StatusCode::kNotFound);

    // Re-seed d with C1..C3 and c with C1 so both have something to lose.
    INFERGATE_CHECK(core.rememberPrefixBlocks("remember-d", {0xC1ULL, 0xC2ULL, 0xC3ULL}).ok());
    INFERGATE_CHECK(core.rememberPrefixBlocks("remember-c", {0xC1ULL}).ok());
    auto clear_d = core.clearPrefixBlocks("remember-d");
    INFERGATE_CHECK(clear_d.ok());
    INFERGATE_CHECK(clear_d.value().backend_id == "remember-d");
    INFERGATE_CHECK(clear_d.value().forgotten == 3U);   // exactly what was resident
    INFERGATE_CHECK(clear_d.value().remembered == 0U);
    INFERGATE_CHECK(clear_d.value().remaining == 0U);
    // Replay: already empty -> 0, not an error (two AllBlocksCleared with no
    // traffic in between is a normal sequence, not a misconfigured feed).
    auto clear_d_replay = core.clearPrefixBlocks("remember-d");
    INFERGATE_CHECK(clear_d_replay.ok());
    INFERGATE_CHECK(clear_d_replay.value().forgotten == 0U);
    INFERGATE_CHECK(clear_d_replay.value().remaining == 0U);
    // d is cold for the chain, so the probe no longer lands there on affinity.
    auto after_clear_d = core.pickEndpoint(remember_probe);
    INFERGATE_CHECK(after_clear_d.ok());
    INFERGATE_CHECK(after_clear_d.value().prefix_affinity < 1.0);
    CompletionReport after_clear_d_done;
    after_clear_d_done.lease_id = after_clear_d.value().lease_id;
    after_clear_d_done.success = false;
    INFERGATE_CHECK(core.completeLease(after_clear_d_done).ok());
    // c was NOT cleared: forgetting its block still reports a hit.
    auto c_survivor = core.forgetPrefixBlocks("remember-c", {0xC1ULL});
    INFERGATE_CHECK(c_survivor.ok());
    INFERGATE_CHECK(c_survivor.value().forgotten == 1U);
    // A BlockStored after the clear re-learns normally.
    auto relearn = core.rememberPrefixBlocks("remember-d", {0xC1ULL});
    INFERGATE_CHECK(relearn.ok());
    INFERGATE_CHECK(relearn.value().remembered == 1U);
    INFERGATE_CHECK(core.clearPrefixBlocks("remember-d").value().forgotten == 1U);


    // Runtime telemetry must update the immutable scheduler snapshot and affect
    // subsequent routing without a config reload.
    auto telemetry_a = makeBackend("telemetry-a", 9401);
    auto telemetry_b = makeBackend("telemetry-b", 9402);
    INFERGATE_CHECK(core.replaceBackends({telemetry_a, telemetry_b}).ok());
    BackendTelemetryReport telemetry;
    telemetry.backend_id = "telemetry-a";
    telemetry.queue_depth = 8U;
    telemetry.kv_cache_used_tokens = 9000U;
    telemetry.cached_prefixes = std::vector<std::string>{"hot-prefix-runtime"};
    INFERGATE_CHECK(core.reportTelemetry(telemetry).ok());
    auto telemetry_snapshot = core.snapshot();
    const auto telemetry_it = std::find_if(
        telemetry_snapshot->backends.begin(), telemetry_snapshot->backends.end(),
        [](const BackendInfo& backend) { return backend.backend_id == "telemetry-a"; });
    INFERGATE_CHECK(telemetry_it != telemetry_snapshot->backends.end());
    INFERGATE_CHECK(telemetry_it->queue_depth == 8U);
    INFERGATE_CHECK(telemetry_it->kv_cache_used_tokens == 9000U);
    INFERGATE_CHECK(telemetry_it->hasCachedPrefix("hot-prefix-runtime"));

    PickRequest telemetry_request;
    telemetry_request.model = "demo-model";
    telemetry_request.request_id = "req-telemetry";
    telemetry_request.estimated_input_tokens = 256U;
    telemetry_request.max_output_tokens = 128U;
    auto telemetry_pick = core.pickEndpoint(telemetry_request);
    INFERGATE_CHECK(telemetry_pick.ok());
    INFERGATE_CHECK(telemetry_pick.value().backend_id == "telemetry-b");
    done.lease_id = telemetry_pick.value().lease_id;
    INFERGATE_CHECK(core.completeLease(done).ok());

    PickRequest impossible = long_request;
    impossible.request_id = "req-impossible";
    impossible.estimated_input_tokens = 16000U;
    impossible.max_output_tokens = 1000U;
    auto no_backend = core.pickEndpoint(impossible);
    INFERGATE_CHECK(!no_backend.ok());

    return EXIT_SUCCESS;
}
