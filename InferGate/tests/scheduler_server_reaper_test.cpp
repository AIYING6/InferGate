#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>

#include "infergate/scheduler/scheduler_core.h"
#include "infergate/scheduler/scheduler_server.h"
#include "nebula/net/event_loop.h"
#include "test_support.h"

int main() {
    using namespace infergate::scheduler;
    using namespace std::chrono_literals;

    nebula::net::EventLoop loop;
    auto core = std::make_shared<SchedulerCore>(30ms);

    BackendInfo backend;
    backend.backend_id = "reaper-backend";
    backend.host = "127.0.0.1";
    backend.port = 19090;
    backend.models = {"demo-model"};
    backend.capacity = 1U;
    INFERGATE_CHECK(core->replaceBackends({backend}).ok());

    SchedulerServer server(&loop, 0U, core);
    server.start();

    auto pick = core->pickEndpoint({"demo-model", "reaper-request"});
    INFERGATE_CHECK(pick.ok());
    INFERGATE_CHECK(core->activeLeaseCount() == 1U);

    loop.runAfter(180ms, [&loop] { loop.quit(); });
    loop.loop();

    INFERGATE_CHECK(core->activeLeaseCount() == 0U);
    INFERGATE_CHECK(core->snapshot()->backends[0].active_leases == 0U);
    return EXIT_SUCCESS;
}
