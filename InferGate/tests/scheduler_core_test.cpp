#include <chrono>
#include <cstdlib>
#include <thread>
#include <vector>

#include "infergate/scheduler/scheduler_core.h"
#include "test_support.h"

namespace {

infergate::scheduler::BackendInfo makeBackend(std::string id,
                                               std::uint16_t port,
                                               std::size_t capacity = 1U) {
    infergate::scheduler::BackendInfo backend;
    backend.backend_id = std::move(id);
    backend.host = "127.0.0.1";
    backend.port = port;
    backend.models = {"demo-model"};
    backend.capacity = capacity;
    backend.ewma_ttft_ms = 100.0;
    return backend;
}

}  // namespace

int main() {
    using namespace infergate::scheduler;

    SchedulerCore core(std::chrono::milliseconds(200));
    INFERGATE_CHECK(core.replaceBackends(
                            {makeBackend("backend-a", 9001),
                             makeBackend("backend-b", 9002)})
                        .ok());

    const auto before = core.snapshot();
    INFERGATE_CHECK(before->version > 0U);
    INFERGATE_CHECK(before->backends[0].active_leases == 0U);

    auto first = core.pickEndpoint({"demo-model", "req-1"});
    INFERGATE_CHECK(first.ok());
    INFERGATE_CHECK(first.value().backend_id == "backend-a");
    INFERGATE_CHECK(first.value().policy_version == core.snapshot()->version);
    const auto first_version = first.value().policy_version;

    auto second = core.pickEndpoint({"demo-model", "req-2"});
    INFERGATE_CHECK(second.ok());
    INFERGATE_CHECK(second.value().backend_id == "backend-b");
    INFERGATE_CHECK(second.value().policy_version > first_version);
    INFERGATE_CHECK(second.value().policy_version == core.snapshot()->version);
    auto full = core.pickEndpoint({"demo-model", "req-3"});
    INFERGATE_CHECK(!full.ok());

    // 旧 Snapshot 必须保持不变，新 Snapshot 才看到 Active Lease。
    INFERGATE_CHECK(before->backends[0].active_leases == 0U);
    const auto reserved_snapshot = core.snapshot();
    INFERGATE_CHECK(reserved_snapshot->backends[0].active_leases == 1U);
    INFERGATE_CHECK(reserved_snapshot->backends[1].active_leases == 1U);

    CompletionReport completion;
    completion.lease_id = first.value().lease_id;
    completion.success = true;
    completion.ttft_ms = 300U;
    INFERGATE_CHECK(core.completeLease(completion).ok());
    auto after_release = core.pickEndpoint({"demo-model", "req-4"});
    INFERGATE_CHECK(after_release.ok());
    INFERGATE_CHECK(after_release.value().backend_id == "backend-a");

    CompletionReport unknown;
    unknown.lease_id = "missing";
    INFERGATE_CHECK(!core.completeLease(unknown).ok());

    SchedulerCore ttl_core(std::chrono::milliseconds(30));
    INFERGATE_CHECK(ttl_core.replaceBackends({makeBackend("ttl", 9010)}).ok());
    auto ttl_pick = ttl_core.pickEndpoint({"demo-model", "ttl-1"});
    INFERGATE_CHECK(ttl_pick.ok());
    INFERGATE_CHECK(ttl_core.activeLeaseCount() == 1U);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    INFERGATE_CHECK(ttl_core.renewLease(ttl_pick.value().lease_id).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    INFERGATE_CHECK(ttl_core.reapExpiredLeases() == 0U);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    INFERGATE_CHECK(ttl_core.reapExpiredLeases() == 1U);
    INFERGATE_CHECK(ttl_core.activeLeaseCount() == 0U);
    INFERGATE_CHECK(ttl_core.pickEndpoint({"demo-model", "ttl-2"}).ok());

    // A scheduler restart loses in-memory lease ownership, but a stale proxy
    // must never be able to renew or complete a newly-created lease whose
    // sequence number happens to be reused by the new process incarnation.
    SchedulerCore old_instance(std::chrono::milliseconds(200), "boot-old");
    SchedulerCore new_instance(std::chrono::milliseconds(200), "boot-new");
    INFERGATE_CHECK(old_instance.replaceBackends({makeBackend("restart", 9011)}).ok());
    INFERGATE_CHECK(new_instance.replaceBackends({makeBackend("restart", 9011)}).ok());
    auto old_pick = old_instance.pickEndpoint({"demo-model", "restart-old"});
    auto new_pick = new_instance.pickEndpoint({"demo-model", "restart-new"});
    INFERGATE_CHECK(old_pick.ok());
    INFERGATE_CHECK(new_pick.ok());
    INFERGATE_CHECK(old_pick.value().lease_id != new_pick.value().lease_id);
    INFERGATE_CHECK(!new_instance.renewLease(old_pick.value().lease_id).ok());
    CompletionReport stale_completion;
    stale_completion.lease_id = old_pick.value().lease_id;
    stale_completion.success = true;
    INFERGATE_CHECK(!new_instance.completeLease(stale_completion).ok());
    INFERGATE_CHECK(new_instance.activeLeaseCount() == 1U);
    CompletionReport fresh_completion;
    fresh_completion.lease_id = new_pick.value().lease_id;
    fresh_completion.success = true;
    INFERGATE_CHECK(new_instance.completeLease(fresh_completion).ok());
    INFERGATE_CHECK(new_instance.activeLeaseCount() == 0U);

    BackendRegistry registry;
    auto offline = makeBackend("offline", 9020);
    offline.lifecycle = LifecycleState::kDraining;
    auto unhealthy = makeBackend("unhealthy", 9021);
    unhealthy.health = HealthState::kUnhealthy;
    auto open = makeBackend("open", 9022);
    open.circuit = CircuitState::kOpen;
    auto ready = makeBackend("ready", 9023);
    INFERGATE_CHECK(registry.replaceBackends(
                            {offline, unhealthy, open, ready})
                        .ok());
    auto filtered = registry.reserveBest("demo-model");
    INFERGATE_CHECK(filtered.ok());
    INFERGATE_CHECK(filtered.value().backend_id == "ready");

    // Backend rejection classification: request-side 4xx is not a backend
    // health signal, 429 and 5xx are. This drives whether the proxy charges a
    // backend non-2xx to the scheduler's EWMA error rate.
    INFERGATE_CHECK(!backendRejectionCountsAsFailure(400));
    INFERGATE_CHECK(!backendRejectionCountsAsFailure(404));
    INFERGATE_CHECK(!backendRejectionCountsAsFailure(422));
    INFERGATE_CHECK(backendRejectionCountsAsFailure(429));
    INFERGATE_CHECK(backendRejectionCountsAsFailure(500));
    INFERGATE_CHECK(backendRejectionCountsAsFailure(503));
    INFERGATE_CHECK(!backendRejectionCountsAsFailure(200));

    // A request-side 4xx (success=true to the scheduler) must not move the
    // error rate, while a 5xx (success=false) must.
    SchedulerCore classify_core(std::chrono::milliseconds(500));
    INFERGATE_CHECK(classify_core.replaceBackends({makeBackend("c", 9030, 4U)}).ok());
    auto ok_pick = classify_core.pickEndpoint({"demo-model", "ok"});
    INFERGATE_CHECK(ok_pick.ok());
    CompletionReport ok_report;
    ok_report.lease_id = ok_pick.value().lease_id;
    ok_report.success = true;
    INFERGATE_CHECK(classify_core.completeLease(ok_report).ok());
    INFERGATE_CHECK(classify_core.snapshot()->backends[0].recent_error_rate < 0.01);

    auto bad_pick = classify_core.pickEndpoint({"demo-model", "bad"});
    INFERGATE_CHECK(bad_pick.ok());
    CompletionReport bad_report;
    bad_report.lease_id = bad_pick.value().lease_id;
    bad_report.success = false;
    INFERGATE_CHECK(classify_core.completeLease(bad_report).ok());
    INFERGATE_CHECK(classify_core.snapshot()->backends[0].recent_error_rate > 0.1);

    return EXIT_SUCCESS;
}
