#include "infergate/backend/http_backend_client.h"

#include <atomic>
#include <future>
#include <iostream>
#include <utility>

#include "nebula/net/buffer.h"
#include "nebula/net/event_loop.h"
#include "nebula/net/event_loop_thread.h"
#include "nebula/net/inet_address.h"
#include "nebula/net/tcp_client.h"
#include "nebula/net/tcp_connection.h"

namespace infergate::backend {
namespace {

using nebula::base::Status;
using nebula::base::StatusCode;

std::atomic_size_t g_backend_client_id{0};

infergate::http::ParserLimits streamingParserLimits() {
    infergate::http::ParserLimits limits;
    // 流式响应不会把完整 Body 保存在内存中，因此总流量上限可以高于普通 JSON Body。
    limits.max_body_bytes = 64U * 1024U * 1024U;
    return limits;
}

}  // namespace

void BackendRequestHandle::cancel() {
    bool expected = false;
    if (!cancellation_requested_.compare_exchange_strong(expected, true)) {
        return;
    }
    if (const auto owner = owner_.lock()) {
        owner->cancel(request_id_);
    }
}

std::shared_ptr<HttpBackendClient> HttpBackendClient::create(
    std::string host, std::uint16_t port, std::size_t max_queue_size,
    std::chrono::milliseconds request_timeout) {
    auto client = std::shared_ptr<HttpBackendClient>(new HttpBackendClient(
        nullptr, std::move(host), port, max_queue_size, request_timeout));
    client->initialize();
    return client;
}

std::shared_ptr<HttpBackendClient> HttpBackendClient::create(
    nebula::net::EventLoop* loop, std::string host, std::uint16_t port,
    std::size_t max_queue_size, std::chrono::milliseconds request_timeout) {
    if (loop == nullptr) {
        throw std::invalid_argument("External backend EventLoop must not be null");
    }
    auto client = std::shared_ptr<HttpBackendClient>(new HttpBackendClient(
        loop, std::move(host), port, max_queue_size, request_timeout));
    client->initialize();
    return client;
}

HttpBackendClient::HttpBackendClient(nebula::net::EventLoop* external_loop,
                                     std::string host, std::uint16_t port,
                                     std::size_t max_queue_size,
                                     std::chrono::milliseconds request_timeout)
    : host_(std::move(host)),
      port_(port),
      max_queue_size_(max_queue_size),
      request_timeout_(request_timeout),
      loop_(external_loop),
      streaming_response_parser_(streamingParserLimits()) {
    if (host_.empty()) {
        throw std::invalid_argument("Backend host must not be empty");
    }
    if (port_ == 0U) {
        throw std::invalid_argument("Backend port must be non-zero");
    }
    if (max_queue_size_ == 0U) {
        throw std::invalid_argument("Backend queue limit must be positive");
    }
    if (request_timeout_ <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("Backend request timeout must be positive");
    }
}

void HttpBackendClient::initialize() {
    if (loop_ == nullptr) {
        loop_thread_ = std::make_unique<nebula::net::EventLoopThread>(
            nebula::net::EventLoopThread::ThreadInitCallback{},
            "infergate-backend-client");
        loop_ = loop_thread_->startLoop();
    }
    client_ = nebula::net::TcpClient::create(
        loop_, nebula::net::InetAddress(host_, port_),
        "InferGateBackendClient-" + std::to_string(g_backend_client_id.fetch_add(1) + 1U));

    const std::weak_ptr<HttpBackendClient> weak_self = weak_from_this();
    client_->setConnectionCallback([weak_self](const nebula::net::TcpConnectionPtr& connection) {
        if (auto self = weak_self.lock()) {
            self->onConnection(connection);
        }
    });
    client_->setMessageCallback(
        [weak_self](const nebula::net::TcpConnectionPtr& connection,
                    nebula::net::Buffer* buffer, nebula::net::Timestamp) {
            if (auto self = weak_self.lock()) {
                self->onMessage(connection, buffer);
            }
        });
}

HttpBackendClient::~HttpBackendClient() { stop(); }

void HttpBackendClient::start() {
    bool expected = false;
    if (!started_.compare_exchange_strong(expected, true)) {
        return;
    }
    stopping_.store(false);
    client_->connect();
}

void HttpBackendClient::stop() {
    if (!client_ || !loop_) {
        return;
    }
    bool expected = false;
    if (!stopping_.compare_exchange_strong(expected, true)) {
        return;
    }

    auto stop_in_loop = [this] {
        failCurrentInLoop(Status(StatusCode::kUnavailable, "Backend client is stopping"));
        failAllQueuedInLoop(Status(StatusCode::kUnavailable, "Backend client is stopping"));
        client_->stop();
    };

    if (loop_->isInLoopThread()) {
        stop_in_loop();
        return;
    }

    auto completion = std::make_shared<std::promise<void>>();
    auto future = completion->get_future();
    loop_->queueInLoop([this, completion, stop_in_loop = std::move(stop_in_loop)]() mutable {
        stop_in_loop();
        loop_->queueInLoop([completion] { completion->set_value(); });
    });
    future.wait();
    client_.reset();
    if (loop_thread_) {
        loop_thread_.reset();
    }
    loop_ = nullptr;
    started_.store(false);
}

HttpBackendClient::RequestHandle HttpBackendClient::post(
    std::string path, std::string body, infergate::http::HeaderMap headers,
    Callback callback) {
    if (!callback) {
        throw std::invalid_argument("Backend callback must not be empty");
    }
    PendingRequest pending;
    pending.id = next_request_id_.fetch_add(1U);
    pending.mode = RequestMode::kBuffered;
    pending.request.method = "POST";
    pending.request.path = std::move(path);
    pending.request.headers = std::move(headers);
    pending.request.headers["host"] = host_ + ":" + std::to_string(port_);
    pending.request.headers["content-type"] = "application/json";
    pending.request.body = std::move(body);
    pending.request.keep_alive = true;
    pending.callback = std::move(callback);
    return enqueue(std::move(pending));
}

HttpBackendClient::RequestHandle HttpBackendClient::postStream(
    std::string path, std::string body, infergate::http::HeaderMap headers,
    StreamCallbacks callbacks) {
    if (!callbacks.on_headers || !callbacks.on_body || !callbacks.on_complete) {
        throw std::invalid_argument("Streaming Backend callback must not be empty");
    }
    PendingRequest pending;
    pending.id = next_request_id_.fetch_add(1U);
    pending.mode = RequestMode::kStreaming;
    pending.request.method = "POST";
    pending.request.path = std::move(path);
    pending.request.headers = std::move(headers);
    pending.request.headers["host"] = host_ + ":" + std::to_string(port_);
    pending.request.headers["content-type"] = "application/json";
    pending.request.headers["accept"] = "text/event-stream";
    pending.request.body = std::move(body);
    pending.request.keep_alive = true;
    pending.stream_callbacks = std::move(callbacks);
    return enqueue(std::move(pending));
}

HttpBackendClient::RequestHandle HttpBackendClient::enqueue(PendingRequest request) {
    const std::uint64_t request_id = request.id;
    auto handle = std::shared_ptr<BackendRequestHandle>(
        new BackendRequestHandle(weak_from_this(), request_id));
    if (loop_ == nullptr || stopping_.load()) {
        const Status status(StatusCode::kUnavailable, "Backend client is not started or is stopping");
        if (request.mode == RequestMode::kStreaming) {
            request.stream_callbacks.on_complete(status);
        } else {
            request.callback(status);
        }
        return handle;
    }

    const std::weak_ptr<HttpBackendClient> weak_self = weak_from_this();
    loop_->queueInLoop([weak_self, request = std::move(request)]() mutable {
        if (auto self = weak_self.lock()) {
            self->enqueueInLoop(std::move(request));
        } else if (request.mode == RequestMode::kStreaming) {
            request.stream_callbacks.on_complete(
                Status(StatusCode::kUnavailable, "Backend client has been destroyed"));
        } else {
            request.callback(Status(StatusCode::kUnavailable, "Backend client has been destroyed"));
        }
    });
    return handle;
}

void HttpBackendClient::cancel(std::uint64_t request_id) {
    if (loop_ == nullptr) {
        return;
    }
    const std::weak_ptr<HttpBackendClient> weak_self = weak_from_this();
    loop_->runInLoop([weak_self, request_id] {
        if (auto self = weak_self.lock()) {
            self->cancelInLoop(request_id);
        }
    });
}

std::size_t HttpBackendClient::queuedRequestCount() const {
    return pending_request_count_.load(std::memory_order_relaxed);
}

void HttpBackendClient::onConnection(const nebula::net::TcpConnectionPtr& connection) {
    loop_->assertInLoopThread();
    if (connection->connected()) {
        trySendNextInLoop();
        return;
    }
    failCurrentInLoop(Status(StatusCode::kUnavailable, "Backend TCP connection closed"));
}

void HttpBackendClient::onMessage(const nebula::net::TcpConnectionPtr& connection,
                                  nebula::net::Buffer* buffer) {
    loop_->assertInLoopThread();
    if (!current_.has_value()) {
        std::cerr << "Received backend HTTP response without a matching request; closing connection\n";
        buffer->retrieveAll();
        connection->forceClose();
        return;
    }
    if (current_->mode == RequestMode::kStreaming) {
        handleStreamingMessage(connection, buffer);
    } else {
        handleBufferedMessage(connection, buffer);
    }
}

void HttpBackendClient::handleBufferedMessage(
    const nebula::net::TcpConnectionPtr& connection, nebula::net::Buffer* buffer) {
    infergate::http::HttpResponse response;
    std::string error;
    const auto state = response_parser_.parse(buffer, &response, &error);
    if (state == infergate::http::ParseState::kNeedMoreData) {
        return;
    }
    if (state == infergate::http::ParseState::kError) {
        failCurrentInLoop(Status(StatusCode::kProtocolError,
                                 "Failed to parse backend HTTP response: " + error));
        connection->forceClose();
        return;
    }

    cancelCurrentTimeoutInLoop();
    auto callback = std::move(current_->callback);
    current_.reset();
    pending_request_count_.fetch_sub(1U, std::memory_order_relaxed);
    resetParsersInLoop();
    callback(std::move(response));
    trySendNextInLoop();
}

void HttpBackendClient::handleStreamingMessage(
    const nebula::net::TcpConnectionPtr& connection, nebula::net::Buffer* buffer) {
    const std::uint64_t current_id = current_->id;
    infergate::http::HttpStreamParseOutput output;
    std::string error;
    const auto state = streaming_response_parser_.parse(buffer, &output, &error);
    if (state == infergate::http::HttpStreamParseState::kError) {
        failCurrentInLoop(Status(StatusCode::kProtocolError,
                                 "Failed to parse streaming backend HTTP response: " + error));
        connection->forceClose();
        return;
    }

    if (output.headers.has_value()) {
        current_->stream_callbacks.on_headers(std::move(*output.headers));
        if (!current_.has_value() || current_->id != current_id) {
            return;
        }
    }
    for (auto& body : output.body_chunks) {
        current_->stream_callbacks.on_body(std::move(body));
        if (!current_.has_value() || current_->id != current_id) {
            return;
        }
    }
    if (state == infergate::http::HttpStreamParseState::kComplete || output.complete) {
        finishCurrentStreamInLoop(Status::okStatus());
    }
}

void HttpBackendClient::enqueueInLoop(PendingRequest request) {
    loop_->assertInLoopThread();
    if (stopping_.load()) {
        if (request.mode == RequestMode::kStreaming) {
            request.stream_callbacks.on_complete(
                Status(StatusCode::kUnavailable, "Backend client is stopping"));
        } else {
            request.callback(Status(StatusCode::kUnavailable, "Backend client is stopping"));
        }
        return;
    }
    if (queue_.size() >= max_queue_size_) {
        const Status status(StatusCode::kResourceExhausted,
                            "Backend HTTP request queue is full");
        if (request.mode == RequestMode::kStreaming) {
            request.stream_callbacks.on_complete(status);
        } else {
            request.callback(status);
        }
        return;
    }
    queue_.push_back(std::move(request));
    pending_request_count_.fetch_add(1U, std::memory_order_relaxed);
    trySendNextInLoop();
}

void HttpBackendClient::cancelInLoop(std::uint64_t request_id) {
    loop_->assertInLoopThread();
    if (current_.has_value() && current_->id == request_id) {
        failCurrentInLoop(Status(StatusCode::kCancelled, "Backend request cancelled by upstream"));
        const auto connection = client_->connection();
        if (connection) {
            // HTTP/1.1 没有统一的请求级取消帧。关闭当前连接能够让 Backend 尽快观察 EOF。
            connection->forceClose();
        }
        return;
    }

    for (auto iterator = queue_.begin(); iterator != queue_.end(); ++iterator) {
        if (iterator->id != request_id) {
            continue;
        }
        PendingRequest request = std::move(*iterator);
        queue_.erase(iterator);
        pending_request_count_.fetch_sub(1U, std::memory_order_relaxed);
        const Status status(StatusCode::kCancelled, "Queued backend request was cancelled");
        if (request.mode == RequestMode::kStreaming) {
            request.stream_callbacks.on_complete(status);
        } else {
            request.callback(status);
        }
        return;
    }
}

void HttpBackendClient::trySendNextInLoop() {
    loop_->assertInLoopThread();
    if (current_.has_value() || queue_.empty() || !client_->connected()) {
        return;
    }
    current_ = std::move(queue_.front());
    queue_.pop_front();
    resetParsersInLoop();
    const auto connection = client_->connection();
    if (!connection) {
        queue_.push_front(std::move(*current_));
        current_.reset();
        return;
    }
    const std::uint64_t request_id = current_->id;
    const std::weak_ptr<HttpBackendClient> weak_self = weak_from_this();
    current_->timeout_timer = loop_->runAfter(request_timeout_, [weak_self, request_id] {
        if (auto self = weak_self.lock()) {
            self->onRequestTimeoutInLoop(request_id);
        }
    });
    connection->send(infergate::http::serializeRequest(current_->request));
}

void HttpBackendClient::finishCurrentStreamInLoop(Status status) {
    loop_->assertInLoopThread();
    if (!current_.has_value() || current_->mode != RequestMode::kStreaming) {
        return;
    }
    cancelCurrentTimeoutInLoop();
    auto callback = std::move(current_->stream_callbacks.on_complete);
    current_.reset();
    pending_request_count_.fetch_sub(1U, std::memory_order_relaxed);
    resetParsersInLoop();
    callback(std::move(status));
    trySendNextInLoop();
}

void HttpBackendClient::failCurrentInLoop(Status status) {
    loop_->assertInLoopThread();
    if (!current_.has_value()) {
        return;
    }
    cancelCurrentTimeoutInLoop();
    PendingRequest request = std::move(*current_);
    current_.reset();
    pending_request_count_.fetch_sub(1U, std::memory_order_relaxed);
    resetParsersInLoop();
    if (request.mode == RequestMode::kStreaming) {
        request.stream_callbacks.on_complete(std::move(status));
    } else {
        request.callback(std::move(status));
    }
    trySendNextInLoop();
}

void HttpBackendClient::onRequestTimeoutInLoop(std::uint64_t request_id) {
    loop_->assertInLoopThread();
    if (!current_.has_value() || current_->id != request_id) {
        return;
    }
    PendingRequest request = std::move(*current_);
    current_.reset();
    pending_request_count_.fetch_sub(1U, std::memory_order_relaxed);
    resetParsersInLoop();
    const Status status(StatusCode::kDeadlineExceeded, "Backend HTTP request timed out");
    if (request.mode == RequestMode::kStreaming) {
        request.stream_callbacks.on_complete(status);
    } else {
        request.callback(status);
    }
    const auto connection = client_->connection();
    if (connection) {
        // HTTP/1.1 连接不能可靠复用超时请求后的字节流；关闭后由 TcpClient 重连。
        connection->forceClose();
    }
}

void HttpBackendClient::cancelCurrentTimeoutInLoop() {
    loop_->assertInLoopThread();
    if (current_.has_value() && current_->timeout_timer.valid()) {
        loop_->cancel(current_->timeout_timer);
        current_->timeout_timer = nebula::net::TimerId{};
    }
}

void HttpBackendClient::failAllQueuedInLoop(Status status) {
    loop_->assertInLoopThread();
    while (!queue_.empty()) {
        PendingRequest request = std::move(queue_.front());
        queue_.pop_front();
        pending_request_count_.fetch_sub(1U, std::memory_order_relaxed);
        if (request.mode == RequestMode::kStreaming) {
            request.stream_callbacks.on_complete(status);
        } else {
            request.callback(status);
        }
    }
}

void HttpBackendClient::resetParsersInLoop() {
    loop_->assertInLoopThread();
    response_parser_ = infergate::http::HttpResponseParser{};
    streaming_response_parser_.reset();
}

}  // namespace infergate::backend
