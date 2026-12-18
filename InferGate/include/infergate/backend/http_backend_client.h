#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "infergate/http/http_message.h"
#include "infergate/http/http_parser.h"
#include "infergate/http/http_stream_parser.h"
#include "nebula/base/noncopyable.h"
#include "nebula/base/result.h"
#include "nebula/base/status.h"
#include "nebula/net/timer.h"

namespace nebula::net {
class EventLoop;
class Buffer;
class EventLoopThread;
class TcpClient;
class TcpConnection;
using TcpConnectionPtr = std::shared_ptr<TcpConnection>;
}

namespace infergate::backend {

class HttpBackendClient;

/**
 * 文件作用：
 *   表示一条可取消的 Backend HTTP 请求。取消当前流式请求时，客户端会关闭对应
 *   Backend TCP 连接，使服务端尽快观察到断开并停止继续生成。
 */
class BackendRequestHandle final : private nebula::base::NonCopyable {
  public:
    void cancel();
    [[nodiscard]] std::uint64_t requestId() const noexcept { return request_id_; }
    [[nodiscard]] bool cancellationRequested() const noexcept {
        return cancellation_requested_.load();
    }

  private:
    friend class HttpBackendClient;
    BackendRequestHandle(std::weak_ptr<HttpBackendClient> owner, std::uint64_t request_id)
        : owner_(std::move(owner)), request_id_(request_id) {}

    std::weak_ptr<HttpBackendClient> owner_;
    std::uint64_t request_id_;
    std::atomic_bool cancellation_requested_{false};
};

/**
 * 文件作用：
 *   使用 NebulaRPC 的 TcpClient 维护一条到推理 Backend 的 HTTP/1.1 Keep-Alive 连接。
 *   同时支持完整响应和增量流式响应。
 *
 * 当前边界：
 *   每条连接同一时刻只发送一个请求；其余请求进入有界 FIFO 队列。取消当前请求
 *   会关闭这条连接，排队请求等待自动重连后继续发送。
 */
class HttpBackendClient final : private nebula::base::NonCopyable,
                                public std::enable_shared_from_this<HttpBackendClient> {
  public:
    using Callback =
        std::function<void(nebula::base::Result<infergate::http::HttpResponse>)>;

    struct StreamCallbacks {
        std::function<void(infergate::http::HttpResponse)> on_headers;
        std::function<void(std::string)> on_body;
        std::function<void(nebula::base::Status)> on_complete;
    };

    using RequestHandle = std::shared_ptr<BackendRequestHandle>;

    static std::shared_ptr<HttpBackendClient> create(
        std::string host, std::uint16_t port, std::size_t max_queue_size = 128U,
        std::chrono::milliseconds request_timeout = std::chrono::seconds(30));
    static std::shared_ptr<HttpBackendClient> create(
        nebula::net::EventLoop* loop, std::string host, std::uint16_t port,
        std::size_t max_queue_size = 128U,
        std::chrono::milliseconds request_timeout = std::chrono::seconds(30));
    ~HttpBackendClient();

    void start();
    void stop();
    RequestHandle post(std::string path, std::string body,
                       infergate::http::HeaderMap headers, Callback callback);
    RequestHandle postStream(std::string path, std::string body,
                             infergate::http::HeaderMap headers,
                             StreamCallbacks callbacks);
    void cancel(std::uint64_t request_id);

    [[nodiscard]] std::size_t queuedRequestCount() const;

  private:
    enum class RequestMode { kBuffered, kStreaming };

    struct PendingRequest {
        std::uint64_t id{0};
        RequestMode mode{RequestMode::kBuffered};
        infergate::http::HttpRequest request;
        Callback callback;
        StreamCallbacks stream_callbacks;
        nebula::net::TimerId timeout_timer;
    };

    HttpBackendClient(nebula::net::EventLoop* external_loop, std::string host,
                      std::uint16_t port, std::size_t max_queue_size,
                      std::chrono::milliseconds request_timeout);
    void initialize();
    RequestHandle enqueue(PendingRequest request);
    void onConnection(const nebula::net::TcpConnectionPtr& connection);
    void onMessage(const nebula::net::TcpConnectionPtr& connection,
                   nebula::net::Buffer* buffer);
    void handleBufferedMessage(const nebula::net::TcpConnectionPtr& connection,
                               nebula::net::Buffer* buffer);
    void handleStreamingMessage(const nebula::net::TcpConnectionPtr& connection,
                                nebula::net::Buffer* buffer);
    void enqueueInLoop(PendingRequest request);
    void cancelInLoop(std::uint64_t request_id);
    void trySendNextInLoop();
    void finishCurrentStreamInLoop(nebula::base::Status status);
    void failCurrentInLoop(nebula::base::Status status);
    void failAllQueuedInLoop(nebula::base::Status status);
    void onRequestTimeoutInLoop(std::uint64_t request_id);
    void cancelCurrentTimeoutInLoop();
    void resetParsersInLoop();

    std::string host_;
    std::uint16_t port_;
    std::size_t max_queue_size_;
    std::chrono::milliseconds request_timeout_;
    std::unique_ptr<nebula::net::EventLoopThread> loop_thread_;
    nebula::net::EventLoop* loop_{nullptr};
    std::shared_ptr<nebula::net::TcpClient> client_;
    std::deque<PendingRequest> queue_;
    std::optional<PendingRequest> current_;
    infergate::http::HttpResponseParser response_parser_;
    infergate::http::HttpStreamingResponseParser streaming_response_parser_;
    std::atomic_uint64_t next_request_id_{1};
    std::atomic_size_t pending_request_count_{0U};
    std::atomic_bool started_{false};
    std::atomic_bool stopping_{false};
};

}  // namespace infergate::backend
