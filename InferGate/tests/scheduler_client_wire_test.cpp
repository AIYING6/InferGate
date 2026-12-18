// Regression test for a use-after-move in SchedulerClient::pickEndpoint.
//
// The callback lambda passed to RpcChannel::callAsync move-captured the
// PickRequest while the same call expression still evaluated
// encodePickRequest(request) as another argument. Argument evaluation order
// is unspecified, so GCC could encode the moved-from object and ship
// {"model":"","request_id":""} to the scheduler. The scheduler then rejected
// the call with INVALID_ARGUMENT and the proxy silently degraded to its local
// snapshot, so leases never reached the scheduler at all.
//
// Every other scheduler test drives SchedulerCore directly; this one is the
// only coverage of the proxy -> scheduler wire path, which is exactly where
// the bug lived.

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>

#include "infergate/scheduler/scheduler_client.h"
#include "infergate/scheduler/scheduler_core.h"
#include "infergate/scheduler/scheduler_server.h"
#include "nebula/base/result.h"
#include "nebula/base/status.h"
#include "nebula/net/event_loop.h"
#include "test_support.h"

namespace {

std::atomic<bool> g_pick_done{false};
std::optional<nebula::base::Result<infergate::scheduler::PickResult>> g_outcome;

}  // namespace

int main() {
    using namespace infergate::scheduler;
    using namespace std::chrono_literals;

    constexpr std::uint16_t kSchedulerPort = 19191;

    nebula::net::EventLoop loop;
    // 2s TTL: long enough that the lease survives the RPC round trip and the
    // assertions below, short enough to keep the test fast.
    auto core = std::make_shared<SchedulerCore>(2000ms);

    BackendInfo backend;
    backend.backend_id = "wire-backend";
    backend.host = "127.0.0.1";
    backend.port = 19192;
    backend.models = {"demo-model"};
    backend.capacity = 2U;
    INFERGATE_CHECK(core->replaceBackends({backend}).ok());

    SchedulerServer server(&loop, kSchedulerPort, core);
    server.start();

    auto client = SchedulerClient::create("127.0.0.1", kSchedulerPort, 2000ms, 5000ms);
    client->start();

    // The channel connects asynchronously on the client's own loop thread. A
    // PickEndpoint issued before the connection is up fails (it is not
    // idempotent) and would legitimately fall back to the local snapshot, so
    // wait until a GetSnapshot round trip has succeeded first.
    bool snapshot_ready = false;
    bool pick_issued = false;
    auto pick_request = PickRequest{"demo-model", "wire-req-1"};
    pick_request.estimated_input_tokens = 7U;
    pick_request.max_output_tokens = 64U;
    pick_request.requires_streaming = true;

    loop.runEvery(10ms, [&]() {
        if (!snapshot_ready) {
            snapshot_ready = client->cachedSnapshot() != nullptr;
            return;
        }
        if (!pick_issued) {
            pick_issued = true;
            client->pickEndpoint(
                std::move(pick_request),
                [&](nebula::base::Result<PickResult> result) {
                    g_outcome.emplace(std::move(result));
                    g_pick_done.store(true, std::memory_order_release);
                });
            return;
        }
        if (g_pick_done.load(std::memory_order_acquire)) loop.quit();
    });
    loop.runAfter(5000ms, [&loop] { loop.quit(); });
    loop.loop();

    INFERGATE_CHECK(snapshot_ready);
    INFERGATE_CHECK(pick_issued);
    INFERGATE_CHECK(g_pick_done.load());
    INFERGATE_CHECK(g_outcome.has_value());
    INFERGATE_CHECK(g_outcome->ok());
    const PickResult& pick = g_outcome->value();
    // A local-snapshot fallback carries no lease and reports local_fallback;
    // both would mean the scheduler never saw a decodable request.
    INFERGATE_CHECK(!pick.local_fallback);
    INFERGATE_CHECK(!pick.lease_id.empty());
    INFERGATE_CHECK(pick.backend_id == "wire-backend");
    INFERGATE_CHECK(pick.lease_ttl == 2000ms);
    // The scheduler must have registered the lease on its side.
    INFERGATE_CHECK(core->activeLeaseCount() == 1U);

    client->stop();
    return EXIT_SUCCESS;
}

