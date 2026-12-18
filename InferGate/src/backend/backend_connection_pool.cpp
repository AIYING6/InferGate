#include "infergate/backend/backend_connection_pool.h"

#include "infergate/backend/load_balancer.h"

#include <stdexcept>
#include <utility>
#include <algorithm>

#include "nebula/net/event_loop_thread.h"

namespace infergate::backend {

std::shared_ptr<BackendConnectionPool> BackendConnectionPool::create(
    std::string host, std::uint16_t port, std::size_t connection_count,
    std::size_t max_queue_per_connection,
    std::chrono::milliseconds request_timeout, std::size_t io_thread_count) {
    return std::shared_ptr<BackendConnectionPool>(new BackendConnectionPool(
        std::move(host), port, connection_count, max_queue_per_connection,
        request_timeout, io_thread_count));
}

BackendConnectionPool::BackendConnectionPool(
    std::string host, std::uint16_t port, std::size_t connection_count,
    std::size_t max_queue_per_connection,
    std::chrono::milliseconds request_timeout, std::size_t io_thread_count) {
    if (connection_count == 0U) {
        throw std::invalid_argument("Backend connection pool size must be greater than zero");
    }
    if (io_thread_count == 0U) {
        throw std::invalid_argument("Backend I/O thread count must be greater than zero");
    }
    io_thread_count = std::min(io_thread_count, connection_count);
    io_threads_.reserve(io_thread_count);
    io_loops_.reserve(io_thread_count);
    for (std::size_t i = 0; i < io_thread_count; ++i) {
        auto thread = std::make_unique<nebula::net::EventLoopThread>(
            nebula::net::EventLoopThread::ThreadInitCallback{},
            "infergate-backend-io-" + std::to_string(i));
        io_loops_.push_back(thread->startLoop());
        io_threads_.push_back(std::move(thread));
    }

    clients_.reserve(connection_count);
    for (std::size_t i = 0; i < connection_count; ++i) {
        clients_.push_back(HttpBackendClient::create(
            io_loops_[i % io_loops_.size()], host, port, max_queue_per_connection,
            request_timeout));
    }
}

BackendConnectionPool::~BackendConnectionPool() { stop(); }

void BackendConnectionPool::start() {
    // Starting each client is non-blocking. Keep the lifecycle lock across the
    // transition so stop() cannot tear down EventLoops between marking the pool
    // started and actually starting its clients.
    std::lock_guard lock(lifecycle_mutex_);
    if (lifecycle_state_ == LifecycleState::kStarted) {
        return;
    }
    if (lifecycle_state_ != LifecycleState::kCreated) {
        // stop() is terminal because it also destroys the owned EventLoops.
        return;
    }
    for (const auto& client : clients_) {
        client->start();
    }
    lifecycle_state_ = LifecycleState::kStarted;
}

void BackendConnectionPool::stop() {
    std::vector<std::shared_ptr<HttpBackendClient>> clients;
    {
        std::lock_guard lock(lifecycle_mutex_);
        if (lifecycle_state_ == LifecycleState::kStopping ||
            lifecycle_state_ == LifecycleState::kStopped) {
            return;
        }
        lifecycle_state_ = LifecycleState::kStopping;
        clients = clients_;
    }

    // HttpBackendClient::stop() synchronously drains its EventLoop callback
    // handshake. Keep every EventLoopThread alive until all clients have
    // completed that handshake, then join the loops before discarding raw
    // EventLoop pointers.
    for (const auto& client : clients) {
        client->stop();
    }

    std::lock_guard lock(lifecycle_mutex_);
    clients_.clear();
    io_threads_.clear();
    io_loops_.clear();
    lifecycle_state_ = LifecycleState::kStopped;
}

BackendConnectionPool::RequestHandle BackendConnectionPool::post(
    std::string path, std::string body, infergate::http::HeaderMap headers,
    Callback callback) {
    if (!callback) {
        throw std::invalid_argument("Backend callback must not be empty");
    }
    auto client = nextClient();
    if (!client) {
        callback(nebula::base::Status(nebula::base::StatusCode::kUnavailable,
                                      "Backend connection pool is not running"));
        return {};
    }
    return client->post(std::move(path), std::move(body), std::move(headers),
                        std::move(callback));
}

BackendConnectionPool::RequestHandle BackendConnectionPool::postStream(
    std::string path, std::string body, infergate::http::HeaderMap headers,
    StreamCallbacks callbacks) {
    if (!callbacks.on_headers || !callbacks.on_body || !callbacks.on_complete) {
        throw std::invalid_argument("Streaming Backend callback must not be empty");
    }
    auto client = nextClient();
    if (!client) {
        callbacks.on_complete(
            nebula::base::Status(nebula::base::StatusCode::kUnavailable,
                                 "Backend connection pool is not running"));
        return {};
    }
    return client->postStream(std::move(path), std::move(body), std::move(headers),
                              std::move(callbacks));
}

std::size_t BackendConnectionPool::connectionCount() const {
    std::lock_guard lock(lifecycle_mutex_);
    return clients_.size();
}

std::size_t BackendConnectionPool::queuedRequestCount() const {
    std::vector<std::shared_ptr<HttpBackendClient>> clients;
    {
        std::lock_guard lock(lifecycle_mutex_);
        clients = clients_;
    }
    std::size_t total = 0U;
    for (const auto& client : clients) {
        total += client->queuedRequestCount();
    }
    return total;
}

std::shared_ptr<HttpBackendClient> BackendConnectionPool::nextClient() {
    std::lock_guard lock(lifecycle_mutex_);
    if (lifecycle_state_ != LifecycleState::kStarted || clients_.empty()) {
        return {};
    }

    // Hot path: one lock + one scan per proxied request. Reuse a thread-local
    // scratch buffer instead of allocating a fresh std::vector every call; the
    // pool size is tiny (default 4) but this removes a malloc/free pair on the
    // request path under load.
    thread_local std::vector<std::size_t> loads;
    loads.clear();
    loads.reserve(clients_.size());
    for (const auto& client : clients_) {
        loads.push_back(client->queuedRequestCount());
    }

    const std::size_t start = next_index_.fetch_add(1U, std::memory_order_relaxed);
    return clients_[detail::selectLeastLoadedIndex(loads, start)];
}

}  // namespace infergate::backend
