#include <atomic>
#include <cstdlib>
#include <thread>
#include <vector>

#include "infergate/proxy/request_context.h"
#include "test_support.h"

int main() {
    infergate::proxy::RequestContext context("req_test");
    INFERGATE_CHECK(context.state() == infergate::proxy::RequestState::kAccepted);
    INFERGATE_CHECK(context.transitionTo(infergate::proxy::RequestState::kDispatching));
    INFERGATE_CHECK(context.transitionTo(infergate::proxy::RequestState::kRunning));
    INFERGATE_CHECK(context.transitionTo(infergate::proxy::RequestState::kStreaming));
    INFERGATE_CHECK(context.markFirstTokenWritten());
    INFERGATE_CHECK(!context.markFirstTokenWritten());
    context.recordOutputEvent();
    context.recordOutputEvent();
    INFERGATE_CHECK(context.gatewayTtft().has_value());
    INFERGATE_CHECK(context.outputEventCount() == 2U);
    context.setSchedulingAssignment("backend-a", "lease-1", true);
    INFERGATE_CHECK(context.backendId() == "backend-a");
    INFERGATE_CHECK(context.leaseId() == "lease-1");
    INFERGATE_CHECK(context.degradedScheduling());

    std::atomic_int winners{0};
    std::vector<std::thread> threads;
    for (int index = 0; index < 16; ++index) {
        threads.emplace_back([&context, &winners, index] {
            const auto state = index % 2 == 0 ? infergate::proxy::RequestState::kCompleted
                                              : infergate::proxy::RequestState::kTimedOut;
            if (context.finishOnce(state)) {
                winners.fetch_add(1);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    INFERGATE_CHECK(winners.load() == 1);
    INFERGATE_CHECK(infergate::proxy::isTerminalState(context.state()));
    INFERGATE_CHECK(!context.finishOnce(infergate::proxy::RequestState::kFailed));
    return EXIT_SUCCESS;
}
