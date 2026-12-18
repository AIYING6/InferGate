#include "infergate/backend/mock_backend_server.h"

#include <chrono>
#include <iostream>
#include <utility>

#include "infergate/http/http_message.h"
#include "infergate/http/sse.h"
#include "nebula/net/buffer.h"
#include "nebula/net/event_loop.h"
#include "nebula/net/inet_address.h"
#include "nebula/net/tcp_connection.h"
#include "nebula/net/tcp_server.h"

namespace infergate::backend {

MockBackendServer::MockBackendServer(nebula::net::EventLoop* loop,
                                     std::uint16_t listen_port,
                                     MockBackendOptions options)
    : loop_(loop),
      server_(std::make_unique<nebula::net::TcpServer>(
          loop, nebula::net::InetAddress(listen_port), "InferMockBackend")),
      options_(std::move(options)) {
    if (loop_ == nullptr) {
        throw std::invalid_argument("Mock backend EventLoop must not be null");
    }
    if (options_.response_delay < std::chrono::milliseconds::zero() ||
        options_.first_token_delay < std::chrono::milliseconds::zero() ||
        options_.token_interval < std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("Mock backend delay must not be negative");
    }
    if (options_.forced_status_code < 100 || options_.forced_status_code > 599) {
        throw std::invalid_argument("forced_status_code is outside the HTTP status-code range");
    }
    if (options_.stream_event_count == 0U) {
        throw std::invalid_argument("stream_event_count must be positive");
    }
    if (options_.stream_payload_bytes > 128U * 1024U) {
        throw std::invalid_argument("stream_payload_bytes must not exceed 128 KiB");
    }
    server_->setThreadCount(0);
    server_->setConnectionCallback(
        [this](const nebula::net::TcpConnectionPtr& connection) { onConnection(connection); });
    server_->setMessageCallback(
        [this](const nebula::net::TcpConnectionPtr& connection,
               nebula::net::Buffer* buffer, nebula::net::Timestamp) {
            onMessage(connection, buffer);
        });
}

MockBackendServer::~MockBackendServer() = default;

void MockBackendServer::start() { server_->start(); }

void MockBackendServer::onConnection(const nebula::net::TcpConnectionPtr& connection) {
    loop_->assertInLoopThread();
    if (connection->connected()) {
        sessions_.try_emplace(connection->name());
        return;
    }
    const auto iterator = sessions_.find(connection->name());
    if (iterator != sessions_.end() && iterator->second.stream) {
        std::cout << "STREAM_CANCELLED connection=" << connection->name()
                  << " sent_events=" << iterator->second.stream->sent_events << '\n';
    }
    sessions_.erase(connection->name());
}

void MockBackendServer::onMessage(const nebula::net::TcpConnectionPtr& connection,
                                  nebula::net::Buffer* buffer) {
    loop_->assertInLoopThread();
    const auto iterator = sessions_.find(connection->name());
    if (iterator == sessions_.end()) {
        connection->forceClose();
        return;
    }
    ConnectionSession& session = iterator->second;
    while (buffer->readableBytes() > 0U) {
        infergate::http::HttpRequest request;
        std::string error;
        const auto state = session.parser.parse(buffer, &request, &error);
        if (state == infergate::http::ParseState::kNeedMoreData) {
            return;
        }
        if (state == infergate::http::ParseState::kError) {
            sendResponse(connection, 400,
                         infergate::openai::makeErrorResponse(
                             "Failed to parse mock-backend HTTP request: " + error,
                             "invalid_request_error", "invalid_http",
                             "backend_parse_error"),
                         false);
            return;
        }
        if (session.busy) {
            sendResponse(connection, 429,
                         infergate::openai::makeErrorResponse(
                             "Backend connection already has an in-flight request", "rate_limit_error",
                             "connection_busy", "backend_busy"),
                         false);
            return;
        }
        session.busy = true;
        handleRequest(connection, std::move(request));
    }
}

void MockBackendServer::handleRequest(const nebula::net::TcpConnectionPtr& connection,
                                      infergate::http::HttpRequest request) {
    if (request.method == "GET" && request.path == "/healthz") {
        finishDelayed(connection, connection->name(), request.keep_alive, 200,
                      R"({"status":"ok","service":"infer-mock-backend"})");
        return;
    }
    if (request.path != "/v1/chat/completions") {
        finishDelayed(connection, connection->name(), request.keep_alive, 404,
                      infergate::openai::makeErrorResponse(
                          "Backend path not found", "invalid_request_error", "not_found",
                          "backend_not_found"));
        return;
    }
    if (request.method != "POST") {
        finishDelayed(connection, connection->name(), request.keep_alive, 405,
                      infergate::openai::makeErrorResponse(
                          "Backend chat completions only supports POST", "invalid_request_error",
                          "method_not_allowed", "backend_method"));
        return;
    }

    auto chat_request = infergate::openai::parseChatCompletionRequest(request.body);
    if (!chat_request.ok()) {
        finishDelayed(connection, connection->name(), request.keep_alive, 400,
                      infergate::openai::makeErrorResponse(
                          chat_request.status().message(), "invalid_request_error",
                          "invalid_chat_request", "backend_invalid"));
        return;
    }
    if (options_.forced_status_code != 200) {
        finishDelayed(connection, connection->name(), request.keep_alive,
                      options_.forced_status_code,
                      infergate::openai::makeErrorResponse(
                          "Mock backend returned an injected failure", "backend_error",
                          "forced_failure", "backend_forced"));
        return;
    }
    if (chat_request.value().stream) {
        startStreaming(connection, chat_request.value(), request.keep_alive);
        return;
    }

    const auto created = std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
    const std::string prefix = options_.backend_name == "mock-backend"
                                   ? "Mock reply: "
                                   : options_.backend_name + " reply: ";
    const std::string content =
        prefix + infergate::openai::lastUserContent(chat_request.value());
    const std::string response = infergate::openai::makeChatCompletionResponse(
        chat_request.value(), content, "chatcmpl_mock_001", created);
    finishDelayed(connection, connection->name(), request.keep_alive, 200, response);
}

void MockBackendServer::startStreaming(
    const nebula::net::TcpConnectionPtr& connection,
    const infergate::openai::ChatCompletionRequest& request, bool keep_alive) {
    const auto session_iterator = sessions_.find(connection->name());
    if (session_iterator == sessions_.end()) {
        connection->forceClose();
        return;
    }

    infergate::http::HttpResponse response;
    response.status_code = 200;
    response.reason = "OK";
    response.keep_alive = keep_alive;
    response.headers["content-type"] = "text/event-stream; charset=utf-8";
    response.headers["cache-control"] = "no-cache";
    response.headers["x-backend-name"] = options_.backend_name;
    connection->send(infergate::http::serializeChunkedResponseHead(response));

    auto stream = std::make_shared<StreamState>();
    stream->request = request;
    stream->keep_alive = keep_alive;
    const auto created = std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
    const std::string stream_id = "chatcmpl_mock_stream";

    for (std::size_t index = 0; index < options_.stream_event_count; ++index) {
        std::string token;
        if (options_.stream_payload_bytes > 0U) {
            token.assign(options_.stream_payload_bytes,
                         static_cast<char>('a' + static_cast<int>(index % 26U)));
        } else if (index == 0U) {
            token = options_.backend_name == "mock-backend"
                        ? "Mock "
                        : options_.backend_name + " ";
        } else if (index + 1U == options_.stream_event_count) {
            token = infergate::openai::lastUserContent(request);
        } else {
            token = "Streaming reply: ";
        }
        stream->events.push_back(infergate::http::serializeSseData(
            infergate::openai::makeChatCompletionChunk(
                request, std::move(token), stream_id, created, index == 0U)));
    }
    stream->events.push_back(infergate::http::serializeSseData(
        infergate::openai::makeChatCompletionChunk(
            request, "", stream_id, created, false, std::string("stop"))));
    if (request.include_usage) {
        stream->events.push_back(infergate::http::serializeSseData(
            infergate::openai::makeChatCompletionUsageChunk(
                request, stream_id, created,
                static_cast<std::int64_t>(options_.stream_event_count))));
    }
    stream->events.push_back(infergate::http::serializeSseData("[DONE]"));
    session_iterator->second.stream = stream;

    std::cout << "STREAM_STARTED connection=" << connection->name()
              << " events=" << stream->events.size() << '\n';
    scheduleNextStreamEvent(connection, connection->name(), stream,
                            options_.first_token_delay);
}

void MockBackendServer::scheduleNextStreamEvent(
    const std::weak_ptr<nebula::net::TcpConnection>& weak_connection,
    std::string connection_name, const std::shared_ptr<StreamState>& stream,
    std::chrono::milliseconds delay) {
    loop_->runAfter(delay,
                    [this, weak_connection, connection_name = std::move(connection_name),
                     stream] {
                        sendNextStreamEvent(weak_connection, connection_name, stream);
                    });
}

void MockBackendServer::sendNextStreamEvent(
    const std::weak_ptr<nebula::net::TcpConnection>& weak_connection,
    const std::string& connection_name, const std::shared_ptr<StreamState>& stream) {
    const auto session_iterator = sessions_.find(connection_name);
    const auto connection = weak_connection.lock();
    if (session_iterator == sessions_.end() || !connection || !connection->connected() ||
        session_iterator->second.stream != stream) {
        return;
    }

    if (options_.fail_after_events > 0U &&
        stream->sent_events >= options_.fail_after_events) {
        std::cout << "STREAM_FORCED_DISCONNECT connection=" << connection_name
                  << " sent_events=" << stream->sent_events << '\n';
        connection->forceClose();
        return;
    }

    if (stream->next_event >= stream->events.size()) {
        connection->send(infergate::http::serializeLastHttpChunk());
        session_iterator->second.busy = false;
        session_iterator->second.stream.reset();
        std::cout << "STREAM_COMPLETED connection=" << connection_name
                  << " sent_events=" << stream->sent_events << '\n';
        if (!stream->keep_alive) {
            connection->shutdown();
        }
        return;
    }

    connection->send(infergate::http::serializeHttpChunk(
        stream->events[stream->next_event]));
    ++stream->next_event;
    ++stream->sent_events;
    scheduleNextStreamEvent(weak_connection, connection_name, stream,
                            options_.token_interval);
}

void MockBackendServer::finishDelayed(
    const std::weak_ptr<nebula::net::TcpConnection>& weak_connection,
    std::string connection_name, bool keep_alive, int status_code, std::string body) {
    loop_->runAfter(options_.response_delay,
                    [this, weak_connection, connection_name = std::move(connection_name),
                     keep_alive, status_code, body = std::move(body)]() mutable {
                        const auto connection = weak_connection.lock();
                        if (!connection || !connection->connected()) {
                            sessions_.erase(connection_name);
                            return;
                        }
                        sendResponse(connection, status_code, std::move(body), keep_alive);
                        const auto iterator = sessions_.find(connection_name);
                        if (iterator != sessions_.end()) {
                            iterator->second.busy = false;
                        }
                    });
}

void MockBackendServer::sendResponse(const nebula::net::TcpConnectionPtr& connection,
                                     int status_code, std::string body, bool keep_alive) {
    infergate::http::HttpResponse response;
    response.status_code = status_code;
    response.reason = infergate::http::reasonPhrase(status_code);
    response.keep_alive = keep_alive;
    response.headers["content-type"] = "application/json; charset=utf-8";
    response.headers["x-backend-name"] = options_.backend_name;
    response.body = std::move(body);
    connection->send(infergate::http::serializeResponse(response));
    if (!keep_alive) {
        connection->shutdown();
    }
}

}  // namespace infergate::backend
