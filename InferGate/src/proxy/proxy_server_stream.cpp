#include "infergate/proxy/proxy_server.h"

#include <iostream>
#include <sstream>
#include <utility>
#include <vector>

#include "infergate/backend/backend_connection_pool.h"
#include "infergate/backend/http_backend_client.h"
#include "infergate/http/http_message.h"
#include "infergate/openai/chat_completion.h"
#include "infergate/scheduler/scheduler_client.h"
#include "nebula/net/event_loop.h"
#include "nebula/net/tcp_connection.h"

namespace infergate::proxy {

void ProxyServer::finishBackendRequest(
    const nebula::net::TcpConnectionPtr& connection,
    const std::shared_ptr<RequestContext>& context, bool request_keep_alive,
    nebula::base::Result<infergate::http::HttpResponse> result) {
    connection->loop()->assertInLoopThread();
    ConnectionSession* session = findActiveSession(connection, context);
    if (session == nullptr || !connection->connected()) {
        context->finishOnce(RequestState::kCancelled);
        return;
    }

    if (!result.ok()) {
        context->finishOnce(result.status().code() == nebula::base::StatusCode::kCancelled
                                ? RequestState::kCancelled
                                : RequestState::kFailed);
        const bool timed_out = result.status().code() == nebula::base::StatusCode::kDeadlineExceeded;
        if (connection->connected()) {
            sendError(connection, timed_out ? 504 : 502,
                      "Failed to get inference backend response: " + result.status().message(),
                      "backend_error", timed_out ? "backend_timeout" : "backend_unavailable",
                      context->requestId(),
                      request_keep_alive);
        }
        reportSchedulerCompletion(*session, context, false,
                                  timed_out ? "backend_timeout" : "backend_unavailable");
        logCompletion(context, timed_out ? "backend_timeout=true" : "");
        clearActiveRequest(*session);
        return;
    }
    if (result.value().status_code < 200 || result.value().status_code >= 300) {
        const int backend_status = result.value().status_code;
        // A 5xx on an explicitly idempotent request gets exactly one replay
        // on the same pool before the failure is surfaced. Retry is spent
        // (retry_consumed) so a second 5xx falls through to pass-through.
        // Returns before transitionTo(kRunning): the replay re-enters this
        // function and Running->Running is not a valid transition.
        if (backend_status >= 500 && !session->retry_consumed &&
            !session->retry_body.empty()) {
            retryBufferedRequestOnce(connection, context, request_keep_alive);
            return;
        }
    }
    (void)context->transitionTo(RequestState::kRunning);
    if (result.value().status_code < 200 || result.value().status_code >= 300) {
        const int backend_status = result.value().status_code;
        // Pass the backend's status code and body through instead of collapsing
        // every rejection into 502. Clients need to distinguish "model not
        // found" (404) or "rate limited" (429) from "gateway cannot reach
        // backend" (502). Scheduler failure accounting follows the same split
        // as streaming: request-side 4xx is not a backend health signal.
        context->finishOnce(RequestState::kFailed);
        sendJson(connection, backend_status, result.value().body,
                 request_keep_alive, context->requestId());
        reportSchedulerCompletion(*session, context,
                                  !infergate::scheduler::backendRejectionCountsAsFailure(
                                      backend_status),
                                  "backend_rejected");
        logCompletion(context, "backend_status=" + std::to_string(backend_status) +
                                   (session->retry_consumed ? " backend_retry=1" : ""));
        clearActiveRequest(*session);
        return;
    }

    if (!session->idempotency_key.empty()) {
        if (redis_idempotency_store_) {
            const std::string key = session->idempotency_key;
            const std::string fingerprint = session->idempotency_fingerprint;
            const std::string response_body = result.value().body;
            const int response_status = result.value().status_code;
            const std::string attempt_id = session->idempotency_attempt_id;
            // Successful completion must not fall through to clearActiveRequest()'s
            // abort path. The blocking Redis write runs outside the Reactor thread.
            session->idempotency_key.clear();
            session->idempotency_fingerprint.clear();
            session->idempotency_attempt_id.clear();
            const bool submitted = redis_blocking_executor_ &&
                redis_blocking_executor_->submit(
                    [this, key, fingerprint, attempt_id, response_body, response_status] {
                        const auto status = redis_idempotency_store_->complete(
                            key, fingerprint, attempt_id,
                            infergate::security::CachedHttpResponse{response_status, response_body});
                        if (!status.ok()) {
                            std::cerr << "Redis idempotency completion failed: "
                                      << status.toString() << '\n';
                        }
                    });
            if (!submitted) {
                std::cerr << "Redis idempotency completion was not submitted: blocking executor overloaded\n";
            }
        } else {
            idempotency_store_.complete(
                session->idempotency_key, session->idempotency_fingerprint,
                session->idempotency_attempt_id,
                infergate::security::CachedHttpResponse{
                result.value().status_code, result.value().body});
        }
    }
    // Non-streaming: the whole body goes out in one write, so the first byte
    // to the client is the only "token" boundary there is. Mark it before the
    // terminal transition (markFirstTokenWritten refuses terminal states) and
    // before reportSchedulerCompletion/logCompletion, both of which read
    // gatewayTtft(). Without this the scheduler's ewma_ttft_ms is never
    // updated from stream=false traffic and every backend keeps its seeded
    // TTFT, so cold non-streaming ties break on backend order instead of
    // measured latency.
    sendJson(connection, 200, result.value().body, request_keep_alive,
             context->requestId());
    (void)context->markFirstTokenWritten();
    context->finishOnce(RequestState::kCompleted);
    reportSchedulerCompletion(*session, context, true, "");
    logCompletion(context);
    clearActiveRequest(*session);
}

void ProxyServer::onBackendStreamHeaders(
    const nebula::net::TcpConnectionPtr& connection,
    const std::shared_ptr<RequestContext>& context,
    infergate::http::HttpResponse response) {
    connection->loop()->assertInLoopThread();
    ConnectionSession* session = findActiveSession(connection, context);
    if (session == nullptr) {
        return;
    }
    (void)context->transitionTo(RequestState::kRunning);
    if (response.status_code < 200 || response.status_code >= 300) {
        // Before any SSE bytes reach the client the HTTP status line is still
        // mutable, so a backend rejection can be passed through verbatim.
        const int backend_status = response.status_code;
        context->finishOnce(RequestState::kFailed);
        sendJson(connection, backend_status, response.body, session->request_keep_alive,
                 context->requestId());
        reportSchedulerCompletion(*session, context,
                                  !infergate::scheduler::backendRejectionCountsAsFailure(
                                      backend_status),
                                  "backend_rejected");
        logCompletion(context, "stream=true backend_status=" +
                                   std::to_string(backend_status));
        clearActiveRequest(*session);
        return;
    }
    if (infergate::http::contentTypeWithoutParameters(
            infergate::http::headerValue(response.headers, "content-type")) !=
        "text/event-stream") {
        failStreamingRequest(connection, *session, context,
                             "Inference backend streaming response is not text/event-stream",
                             "invalid_backend_content_type");
        return;
    }
    sendStreamingHead(connection, context, session->request_keep_alive);
    session->response_started = true;
}

void ProxyServer::onBackendStreamBody(
    const nebula::net::TcpConnectionPtr& connection,
    const std::shared_ptr<RequestContext>& context, std::string body) {
    connection->loop()->assertInLoopThread();
    ConnectionSession* session = findActiveSession(connection, context);
    if (session == nullptr || !session->response_started || !session->sse_parser) {
        return;
    }

    std::vector<infergate::http::SseEvent> events;
    std::string error;
    const auto state = session->sse_parser->feed(body, &events, &error);
    if (state == infergate::http::SseParseState::kError) {
        failStreamingRequest(connection, *session, context,
                             "Failed to parse backend SSE: " + error,
                             "invalid_backend_sse");
        return;
    }

    for (const auto& event : events) {
        if (!sendSseEvent(connection, *session, event)) {
            return;
        }
    }
}

void ProxyServer::onBackendStreamComplete(
    const nebula::net::TcpConnectionPtr& connection,
    const std::shared_ptr<RequestContext>& context, nebula::base::Status status) {
    connection->loop()->assertInLoopThread();
    ConnectionSession* session = findActiveSession(connection, context);
    if (session == nullptr) {
        return;
    }

    if (!status.ok()) {
        if (status.code() == nebula::base::StatusCode::kCancelled &&
            context->state() == RequestState::kCancelled) {
            clearActiveRequest(*session);
            return;
        }
        failStreamingRequest(connection, *session, context,
                             "Backend stream interrupted: " + status.message(),
                             "backend_stream_interrupted");
        return;
    }
    if (!session->done_seen) {
        failStreamingRequest(connection, *session, context,
                             "Backend HTTP stream ended before [DONE]",
                             "missing_done_event");
        return;
    }

    if (connection->connected()) {
        connection->send(infergate::http::serializeLastHttpChunk());
        if (!session->request_keep_alive) {
            connection->shutdown();
        }
    }
    context->finishOnce(RequestState::kCompleted);
    reportSchedulerCompletion(*session, context, true, "");
    logCompletion(context, "stream=true");
    clearActiveRequest(*session);
}

void ProxyServer::sendStreamingHead(
    const nebula::net::TcpConnectionPtr& connection,
    const std::shared_ptr<RequestContext>& context, bool keep_alive) {
    infergate::http::HttpResponse response;
    response.status_code = 200;
    response.reason = "OK";
    response.keep_alive = keep_alive;
    response.headers["content-type"] = "text/event-stream; charset=utf-8";
    response.headers["cache-control"] = "no-cache";
    response.headers["x-request-id"] = context->requestId();
    connection->send(infergate::http::serializeChunkedResponseHead(response));
}

bool ProxyServer::sendSseEvent(
    const nebula::net::TcpConnectionPtr& connection, ConnectionSession& session,
    const infergate::http::SseEvent& event) {
    if (!session.active_context || !connection->connected()) {
        return false;
    }
    const std::string serialized_event = infergate::http::serializeSseEvent(event);
    const std::string chunk = infergate::http::serializeHttpChunk(serialized_event);
    const std::size_t buffered = connection->outputBuffer()->readableBytes();
    if (chunk.size() > options_.stream_hard_limit ||
        buffered > options_.stream_hard_limit - chunk.size()) {
        handleSlowClient(connection, buffered + chunk.size());
        return false;
    }

    if (event.data == "[DONE]") {
        session.done_seen = true;
    } else if (!session.active_context->gatewayTtft().has_value()) {
        (void)session.active_context->transitionTo(RequestState::kStreaming);
        // 基础版 TTFT 以“第一个 SSE 事件提交到客户端连接”为写出时刻。
        (void)session.active_context->markFirstTokenWritten();
    }
    session.active_context->recordOutputEvent();
    connection->send(chunk);
    return true;
}

void ProxyServer::failStreamingRequest(
    const nebula::net::TcpConnectionPtr& connection, ConnectionSession& session,
    const std::shared_ptr<RequestContext>& context, std::string message,
    std::string code) {
    if (!context->finishOnce(RequestState::kFailed)) {
        return;
    }
    const auto request_handle = session.backend_request;
    if (session.response_started && connection->connected()) {
        const std::string error_json = infergate::openai::makeErrorResponse(
            message, "backend_error", code, context->requestId());
        connection->send(infergate::http::serializeHttpChunk(
            infergate::http::serializeSseData(error_json)));
        connection->send(infergate::http::serializeHttpChunk(
            infergate::http::serializeSseData("[DONE]")));
        connection->send(infergate::http::serializeLastHttpChunk());
        connection->shutdown();
    } else if (connection->connected()) {
        sendError(connection, 502, std::move(message), "backend_error",
                  code, context->requestId(), false);
    }
    reportSchedulerCompletion(session, context, false, code);
    logCompletion(context, "stream=true");
    clearActiveRequest(session);
    if (request_handle) {
        request_handle->cancel();
    }
}

void ProxyServer::handleSlowClient(
    const nebula::net::TcpConnectionPtr& connection, std::size_t buffered_bytes) {
    connection->loop()->assertInLoopThread();
    const auto session_ptr = sessionFor(connection);
    if (!session_ptr || !session_ptr->active_context ||
        !session_ptr->response_started ||
        isTerminalState(session_ptr->active_context->state())) {
        return;
    }

    ConnectionSession& session = *session_ptr;
    const auto context = session.active_context;
    const auto request_handle = session.backend_request;
    context->finishOnce(RequestState::kFailed);
    if (options_.console_access_log) {
        std::ostringstream line;
        line << "request_id=" << context->requestId()
             << " state=FAILED error=slow_client buffered_bytes=" << buffered_bytes
             << '\n';
        std::cout << line.str();
    }
    reportSchedulerCompletion(session, context, false, "slow_client");
    clearActiveRequest(session);
    if (request_handle) request_handle->cancel();
    connection->forceClose();
}


}  // namespace infergate::proxy
