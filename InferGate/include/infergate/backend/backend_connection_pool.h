#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <mutex>

#include "infergate/backend/http_backend_client.h"
#include "nebula/base/noncopyable.h"

namespace nebula::net { class EventLoopThread; class EventLoop; }

namespace infergate::backend {

/**
 * A small HTTP/1.1 connection pool for one inference backend endpoint.
 *
 * HttpBackendClient intentionally owns one keep-alive connection and allows one
 * in-flight HTTP/1.1 request on that connection. This pool composes several
 * independent clients so long-running SSE requests do not serialize all traffic
 * to the same backend endpoint.
 */
class BackendConnectionPool final : private nebula::base::NonCopyable {
  public:
    using Callback = HttpBackendClient::Callback;
    using StreamCallbacks = HttpBackendClient::StreamCallbacks;
    using RequestHandle = HttpBackendClient::RequestHandle;

    static std::shared_ptr<BackendConnectionPool> create(
        std::string host, std::uint16_t port, std::size_t connection_count = 4U,
        std::size_t max_queue_per_connection = 64U,
        std::chrono::milliseconds request_timeout = std::chrono::seconds(30),
        std::size_t io_thread_count = 2U);
    ~BackendConnectionPool();

    void start();
    void stop();

    RequestHandle post(std::string path, std::string body,
                       infergate::http::HeaderMap headers, Callback callback);
    RequestHandle postStream(std::string path, std::string body,
                             infergate::http::HeaderMap headers,
                             StreamCallbacks callbacks);

    [[nodiscard]] std::size_t connectionCount() const;
    [[nodiscard]] std::size_t queuedRequestCount() const;

  private:
    BackendConnectionPool(std::string host, std::uint16_t port,
                          std::size_t connection_count,
                          std::size_t max_queue_per_connection,
                          std::chrono::milliseconds request_timeout,
                          std::size_t io_thread_count);

    std::shared_ptr<HttpBackendClient> nextClient();

    enum class LifecycleState {
        kCreated,
        kStarted,
        kStopping,
        kStopped,
    };

    mutable std::mutex lifecycle_mutex_;
    LifecycleState lifecycle_state_{LifecycleState::kCreated};
    std::vector<std::unique_ptr<nebula::net::EventLoopThread>> io_threads_;
    std::vector<nebula::net::EventLoop*> io_loops_;
    std::vector<std::shared_ptr<HttpBackendClient>> clients_;
    std::atomic_size_t next_index_{0U};
};

}  // namespace infergate::backend
