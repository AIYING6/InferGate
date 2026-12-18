#include <atomic>
#include <chrono>
#include <cstdlib>
#include <latch>
#include <thread>

#include "nebula/base/status.h"
#include "nebula/base/worker_pool.h"
#include "test_support.h"

int main() {
    nebula::base::WorkerPool pool(1, 1, "worker-pool-test");
    NEBULA_CHECK(pool.start().ok());

    std::latch first_started(1);
    std::latch allow_first_finish(1);
    std::atomic_int completed{0};

    NEBULA_CHECK(pool.submit([&] {
        first_started.count_down();
        allow_first_finish.wait();
        completed.fetch_add(1);
    }).ok());
    first_started.wait();

    NEBULA_CHECK(pool.submit([&] { completed.fetch_add(1); }).ok());
    const auto overflow = pool.submit([] {});
    NEBULA_CHECK(!overflow.ok());
    NEBULA_CHECK(overflow.code() == nebula::base::StatusCode::kResourceExhausted);

    allow_first_finish.count_down();
    pool.stop();
    NEBULA_CHECK(completed.load() == 2);
    NEBULA_CHECK(!pool.running());
    return EXIT_SUCCESS;
}
