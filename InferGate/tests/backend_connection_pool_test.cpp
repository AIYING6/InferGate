#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <atomic>
#include <thread>
#include <vector>

#include "infergate/backend/backend_connection_pool.h"

int main() {
    auto pool = infergate::backend::BackendConnectionPool::create(
        "127.0.0.1", 19099U, 4U, 8U, std::chrono::milliseconds(100));
    if (pool->connectionCount() != 4U) {
        std::cerr << "unexpected backend connection count\n";
        return EXIT_FAILURE;
    }
    pool->stop();

    // stop() is terminal and post-stop submissions fail safely instead of
    // indexing an empty client vector.
    bool post_rejected = false;
    auto stopped_handle = pool->post(
        "/v1/chat/completions", "{}", {},
        [&post_rejected](auto result) { post_rejected = !result.ok(); });
    if (stopped_handle || !post_rejected) return EXIT_FAILURE;
    pool->stop();  // idempotent

    // Concurrent readers of pool state must remain race-free while stop clears
    // the owned clients/EventLoops.
    auto concurrent_pool = infergate::backend::BackendConnectionPool::create(
        "127.0.0.1", 19098U, 4U, 8U, std::chrono::milliseconds(100));
    concurrent_pool->start();
    std::atomic_bool running{true};
    std::thread observer([&] {
        while (running.load()) {
            (void)concurrent_pool->connectionCount();
            (void)concurrent_pool->queuedRequestCount();
        }
    });
    concurrent_pool->stop();
    running.store(false);
    observer.join();

    bool rejected_zero = false;
    try {
        (void)infergate::backend::BackendConnectionPool::create(
            "127.0.0.1", 19099U, 0U, 8U, std::chrono::milliseconds(100));
    } catch (const std::invalid_argument&) {
        rejected_zero = true;
    }
    if (!rejected_zero) return EXIT_FAILURE;

    std::cout << "BACKEND_CONNECTION_POOL_OK\n";
    return EXIT_SUCCESS;
}
