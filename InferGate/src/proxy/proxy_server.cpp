#include "infergate/proxy/proxy_server.h"

#include <chrono>
#include <iostream>
#include <cctype>
#include <sstream>
#include <utility>
#include <vector>

#include "infergate/backend/backend_connection_pool.h"
#include "infergate/backend/http_backend_client.h"
#include "infergate/http/http_message.h"
#include "infergate/openai/chat_completion.h"
#include "infergate/scheduler/scheduler_client.h"
#include "nebula/net/buffer.h"
#include "nebula/net/event_loop.h"
#include "nebula/net/inet_address.h"
#include "nebula/net/tcp_connection.h"
#include "nebula/net/tcp_server.h"

namespace infergate::proxy {
namespace {

bool validIdempotencyKey(std::string_view key) {
    if (key.empty() || key.size() > 128U) return false;
    for (const char ch : key) {
        const unsigned char value = static_cast<unsigned char>(ch);
        if (!(std::isalnum(value) || ch == '-' || ch == '_' || ch == '.')) return false;
    }
    return true;
}

}  // namespace

ProxyServer::ProxyServer(nebula::net::EventLoop* loop, std::uint16_t listen_port,
                         std::string backend_host, std::uint16_t backend_port,
                         ProxyOptions options)
    : loop_(loop),
      server_(std::make_unique<nebula::net::TcpServer>(
          loop, nebula::net::InetAddress(listen_port), "InferGateProxy")),
      options_(options),
      idempotency_store_(options.idempotency_max_entries,
                         options.idempotency_running_ttl, options.idempotency_ttl) {
    if (loop_ == nullptr) {
        throw std::invalid_argument("Proxy EventLoop must not be null");
    }
    if (options_.stream_high_water_mark == 0U ||
        options_.stream_hard_limit < options_.stream_high_water_mark) {
        throw std::invalid_argument("Streaming high-water mark must be positive and hard limit must be >= high-water mark");
    }
    if (options_.frontend_io_threads == 0U || options_.backend_io_threads == 0U) {
        throw std::invalid_argument("Frontend/Backend I/O thread count must be greater than zero");
    }
    if (options_.require_auth) {
        infergate::security::JwtVerifierOptions auth_options;
        auth_options.secret = options_.jwt_hs256_secret;
        auth_options.issuer = options_.jwt_issuer;
        auth_options.audience = options_.jwt_audience;
        auth_verifier_ = std::make_unique<infergate::security::JwtHs256Verifier>(
            std::move(auth_options));
    }
    if (options_.use_redis_distributed_state) {
        if (options_.redis_connection_pool_size == 0U || options_.redis_worker_threads == 0U ||
            options_.redis_task_queue_capacity == 0U) {
            throw std::invalid_argument("Redis pool/worker/queue sizes must be greater than zero");
        }
        infergate::redis::RedisClientOptions redis_options;
        redis_options.host = options_.redis_host;
        redis_options.port = options_.redis_port;
        redis_options.password = options_.redis_password;
        redis_options.database = options_.redis_database;
        redis_pool_ = std::make_shared<infergate::redis::RedisClientPool>(
            std::move(redis_options), options_.redis_connection_pool_size);
        redis_blocking_executor_ = std::make_unique<infergate::base::BlockingTaskExecutor>(
            options_.redis_worker_threads, options_.redis_task_queue_capacity);
        if (options_.enable_idempotency) {
            redis_idempotency_store_ = std::make_unique<infergate::redis::RedisIdempotencyStore>(
                redis_pool_, options_.redis_key_prefix, options_.idempotency_running_ttl,
                options_.idempotency_ttl);
        }
        if (options_.distributed_rate_limit_rps > 0U) {
            redis_rate_limiter_ = std::make_unique<infergate::redis::RedisFixedWindowRateLimiter>(
                redis_pool_, options_.redis_key_prefix, options_.distributed_rate_limit_rps,
                std::chrono::seconds(1));
        }
    }
    if (!options_.telemetry_jsonl_path.empty()) {
        telemetry_sink_ = std::make_shared<infergate::telemetry::JsonlFileSink>(
            options_.telemetry_jsonl_path);
        telemetry_pipeline_ = std::make_unique<infergate::telemetry::AsyncTelemetryPipeline>(
            telemetry_sink_, options_.telemetry_queue_capacity);
    }
    if (options_.use_scheduler) {
        scheduler_client_ = infergate::scheduler::SchedulerClient::create(
            std::move(backend_host), backend_port,
            options_.scheduler_rpc_timeout,
            options_.scheduler_snapshot_max_age);
    } else {
        direct_backend_client_ = infergate::backend::BackendConnectionPool::create(
            std::move(backend_host), backend_port, options_.backend_connections_per_endpoint,
            64U, options_.backend_request_timeout, options_.backend_io_threads);
    }
    server_->setThreadCount(static_cast<int>(options_.frontend_io_threads));
    const auto lifetime = lifetime_alive_;
    server_->setConnectionCallback(
        [this, lifetime](const nebula::net::TcpConnectionPtr& connection) {
            if (!lifetime->load(std::memory_order_acquire)) return;
            onConnection(connection);
        });
    server_->setMessageCallback(
        [this, lifetime](const nebula::net::TcpConnectionPtr& connection,
                         nebula::net::Buffer* buffer, nebula::net::Timestamp) {
            if (!lifetime->load(std::memory_order_acquire)) return;
            onMessage(connection, buffer);
        });
}

ProxyServer::~ProxyServer() {
    lifetime_alive_->store(false, std::memory_order_release);
    if (telemetry_pipeline_) {
        telemetry_pipeline_->flush();
        telemetry_pipeline_->stop();
    }
    if (redis_blocking_executor_) {
        redis_blocking_executor_->stop();
    }
    if (direct_backend_client_) {
        direct_backend_client_->stop();
    }
    std::vector<std::shared_ptr<infergate::backend::BackendConnectionPool>> dynamic_clients;
    {
        std::lock_guard lock(backend_clients_mutex_);
        for (auto& [endpoint, entry] : backend_clients_) {
            (void)endpoint;
            dynamic_clients.push_back(entry.client);
        }
        backend_clients_.clear();
    }
    for (const auto& client : dynamic_clients) client->stop();
    if (scheduler_client_) {
        scheduler_client_->stop();
    }
}

void ProxyServer::start() {
    if (direct_backend_client_) {
        direct_backend_client_->start();
    }
    if (scheduler_client_) {
        scheduler_client_->start();
    }
    server_->start();
}

void ProxyServer::beginDrain() {
    loop_->assertInLoopThread();
    const bool already = draining_.exchange(true, std::memory_order_acq_rel);
    if (!already) {
        // Deliberately NOT closing the listening socket here. /healthz and
        // /readyz share the same listener as chat traffic; closing it would
        // make the liveness probe fail, and an orchestrator would then kill
        // the pod *during* drain — aborting the very in-flight requests a
        // graceful shutdown is meant to protect. New work is refused at the
        // application layer (503 code=draining) instead, which a readiness
        // probe observes without touching liveness. TcpServer::stopAccepting()
        // exists for services without a health endpoint (e.g. InferScheduler).
        //
        // Always log the transition, even when console_access_log is off: this
        // is a lifecycle event an operator needs to see in container stdout.
        std::cout << "InferGate Proxy entering drain mode: /readyz=503, in-flight="
                  << active_requests_.load(std::memory_order_acquire) << '\n';
    }
}

void ProxyServer::onConnection(const nebula::net::TcpConnectionPtr& connection) {
    connection->loop()->assertInLoopThread();
    if (connection->connected()) {
        connection->setContext(std::make_shared<ConnectionSession>());
        const auto lifetime = lifetime_alive_;
        connection->setHighWaterMarkCallback(
            [this, lifetime](const nebula::net::TcpConnectionPtr& slow_connection,
                             std::size_t buffered_bytes) {
                if (!lifetime->load(std::memory_order_acquire)) return;
                handleSlowClient(slow_connection, buffered_bytes);
            },
            options_.stream_high_water_mark);
        if (options_.console_access_log) {
            std::ostringstream line;
            line << "Proxy accepted connection: " << connection->peerAddress().toIpPort()
                 << '\n';
            std::cout << line.str();
        }
        return;
    }

    if (const auto session = sessionFor(connection)) {
        cancelSessionRequest(*session, RequestState::kCancelled,
                             "Client TCP connection closed");
        connection->clearContext();
    }
    if (options_.console_access_log) {
        std::ostringstream line;
        line << "Proxy connection closed: " << connection->peerAddress().toIpPort() << '\n';
        std::cout << line.str();
    }
}

void ProxyServer::onMessage(const nebula::net::TcpConnectionPtr& connection,
                            nebula::net::Buffer* buffer) {
    connection->loop()->assertInLoopThread();
    const auto session = sessionFor(connection);
    if (!session) {
        connection->forceClose();
        return;
    }

    while (buffer->readableBytes() > 0U) {
        infergate::http::HttpRequest request;
        std::string error;
        const auto state = session->parser.parse(buffer, &request, &error);
        if (state == infergate::http::ParseState::kNeedMoreData) return;
        if (state == infergate::http::ParseState::kError) {
            const std::string request_id = nextRequestId();
            sendError(connection, 400, "Failed to parse HTTP request: " + error,
                      "invalid_request_error", "invalid_http", request_id, false);
            return;
        }
        if (session->busy) {
            const std::string request_id = nextRequestId();
            sendError(connection, 429,
                      "This connection already has an active request; HTTP pipelining is not supported",
                      "rate_limit_error", "connection_busy", request_id, false);
            return;
        }
        session->busy = true;
        handleRequest(connection, std::move(request));
    }
}

void ProxyServer::handleRequest(const nebula::net::TcpConnectionPtr& connection,
                                infergate::http::HttpRequest request) {
    connection->loop()->assertInLoopThread();
    const auto session_ptr = sessionFor(connection);
    if (!session_ptr) {
        connection->forceClose();
        return;
    }
    requests_total_.fetch_add(1U, std::memory_order_relaxed);
    active_requests_.fetch_add(1U, std::memory_order_relaxed);
    const std::string request_id = nextRequestId();
    auto context = std::make_shared<RequestContext>(request_id);
    ConnectionSession& session = *session_ptr;
    session.active_context = context;
    session.request_keep_alive = request.keep_alive;

    if (request.method == "GET" && request.path == "/healthz") {
        context->finishOnce(RequestState::kCompleted);
        sendJson(connection, 200, R"({"status":"ok","service":"infergate-proxy"})",
                 request.keep_alive, request_id);
        logCompletion(context);
        clearActiveRequest(session);
        return;
    }
    // Kubernetes / LB readiness probe. Liveness (/healthz) stays 200 during a
    // drain so the process is not restarted mid-drain; readiness flips to 503
    // so the upstream stops routing new work here (sgl-router semantics).
    if (request.method == "GET" && request.path == "/readyz") {
        const bool ready = !draining();
        context->finishOnce(RequestState::kCompleted);
        sendJson(connection, ready ? 200 : 503,
                 ready ? R"({"status":"ready","service":"infergate-proxy"})"
                       : R"({"status":"draining","service":"infergate-proxy"})",
                 request.keep_alive, request_id);
        logCompletion(context, ready ? "" : "draining=true");
        clearActiveRequest(session);
        return;
    }
    if (request.method == "GET" && request.path == "/metrics") {
        context->finishOnce(RequestState::kCompleted);
        infergate::http::HttpResponse response;
        response.status_code = 200;
        response.reason = infergate::http::reasonPhrase(200);
        response.keep_alive = request.keep_alive;
        response.headers["content-type"] =
            "text/plain; version=0.0.4; charset=utf-8";
        response.headers["x-request-id"] = request_id;
        response.body = prometheusMetrics();
        connection->send(infergate::http::serializeResponse(response));
        if (!request.keep_alive) {
            connection->shutdown();
        }
        logCompletion(context, "metrics_scrape=true");
        clearActiveRequest(session);
        return;
    }
    if (request.path == "/admin/prefix/forget" || request.path == "/admin/prefix/remember" ||
        request.path == "/admin/prefix/clear") {
        const PrefixMutation kind = request.path == "/admin/prefix/forget"
                                        ? PrefixMutation::kForget
                                        : (request.path == "/admin/prefix/remember"
                                               ? PrefixMutation::kRemember
                                               : PrefixMutation::kClear);
        const char* const label = kind == PrefixMutation::kForget    ? "prefix_forget"
                                  : kind == PrefixMutation::kRemember ? "prefix_remember"
                                                                       : "prefix_clear";
        if (request.method != "POST") {
            context->finishOnce(RequestState::kRejected);
            sendError(connection, 405, "Only POST is allowed on this path",
                      "invalid_request_error", "method_not_allowed", request_id,
                      request.keep_alive);
            logCompletion(context);
            clearActiveRequest(session);
            return;
        }
        if (!scheduler_client_) {
            context->finishOnce(RequestState::kRejected);
            sendError(connection, 404,
                      "Prefix-cache correction requires scheduler mode; this proxy is in direct mode",
                      "invalid_request_error", "not_found", request_id, request.keep_alive);
            logCompletion(context, std::string(label) + "=true rejected=direct_mode");
            clearActiveRequest(session);
            return;
        }
        handlePrefixMutation(kind, connection, std::move(request), context, session);
        return;
    }
    if (request.path != "/v1/chat/completions") {
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 404, "Request path not found", "invalid_request_error", "not_found",
                  request_id, request.keep_alive);
        logCompletion(context);
        clearActiveRequest(session);
        return;
    }
    if (request.method != "POST") {
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 405, "This endpoint only supports POST", "invalid_request_error",
                  "method_not_allowed", request_id, request.keep_alive);
        logCompletion(context);
        clearActiveRequest(session);
        return;
    }
    if (draining()) {
        // New work is refused with 503 so clients and load balancers move on
        // immediately; in-flight requests are untouched and keep streaming.
        // Force Connection: close so the rejected client does not park an
        // idle keep-alive connection on an instance that is about to exit.
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 503, "Proxy is draining; retry against another instance",
                  "server_error", "draining", request_id, /*keep_alive=*/false);
        logCompletion(context, "draining=true");
        clearActiveRequest(session);
        return;
    }
    if (auth_verifier_) {
        auto auth = auth_verifier_->verifyAuthorizationHeader(
            infergate::http::headerValue(request.headers, "authorization"));
        if (!auth.ok()) {
            context->finishOnce(RequestState::kRejected);
            sendError(connection, 401, "Authentication failed: " + auth.status().message(),
                      "authentication_error", "invalid_bearer_token", request_id,
                      request.keep_alive);
            logCompletion(context, "auth_failed=true");
            clearActiveRequest(session);
            return;
        }
        session.principal = std::move(auth.value());
    }

    if (infergate::http::contentTypeWithoutParameters(
            infergate::http::headerValue(request.headers, "content-type")) !=
        "application/json") {
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 400, "Content-Type must be application/json",
                  "invalid_request_error", "invalid_content_type", request_id,
                  request.keep_alive);
        logCompletion(context);
        clearActiveRequest(session);
        return;
    }

    auto parsed = infergate::openai::parseChatCompletionRequest(request.body);
    if (!parsed.ok()) {
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 400, parsed.status().message(),
                  "invalid_request_error", "invalid_chat_request", request_id,
                  request.keep_alive);
        logCompletion(context);
        clearActiveRequest(session);
        return;
    }
    auto chat_request = std::move(parsed.value());

    std::string namespaced_key;
    std::string fingerprint;
    const std::string_view raw_idempotency_key =
        infergate::http::headerValue(request.headers, "idempotency-key");
    if (options_.enable_idempotency && !raw_idempotency_key.empty()) {
        if (chat_request.stream) {
            context->finishOnce(RequestState::kRejected);
            sendError(connection, 400,
                      "Idempotency-Key currently supports non-streaming requests only; SSE responses are not replayed",
                      "invalid_request_error", "idempotency_streaming_unsupported",
                      request_id, request.keep_alive);
            logCompletion(context, "idempotency_streaming_unsupported=true");
            clearActiveRequest(session);
            return;
        }
        if (!validIdempotencyKey(raw_idempotency_key)) {
            context->finishOnce(RequestState::kRejected);
            sendError(connection, 400, "Idempotency-Key must contain 1-128 alphanumeric or -_. characters",
                      "invalid_request_error", "invalid_idempotency_key", request_id,
                      request.keep_alive);
            logCompletion(context, "invalid_idempotency_key=true");
            clearActiveRequest(session);
            return;
        }
        const std::string principal_scope = session.principal.has_value()
            ? session.principal->subject : "anonymous";
        namespaced_key = principal_scope + ":" + std::string(raw_idempotency_key);
        fingerprint = infergate::security::IdempotencyStore::sha256Hex(
            request.method + "\n" + request.path + "\n" + request.body);
    }

    const bool requires_distributed_preflight =
        redis_rate_limiter_ != nullptr ||
        (redis_idempotency_store_ != nullptr && !namespaced_key.empty());
    if (requires_distributed_preflight) {
        const std::string subject = session.principal.has_value()
            ? session.principal->subject : "anonymous";
        runDistributedPreflight(connection, std::move(request), context,
                                std::move(chat_request), std::move(namespaced_key),
                                std::move(fingerprint), subject);
        return;
    }

    if (!namespaced_key.empty()) {
        const auto decision = idempotency_store_.begin(namespaced_key, fingerprint);
        if (!applyIdempotencyDecision(connection, context, request, decision,
                                      std::move(namespaced_key), std::move(fingerprint))) {
            return;
        }
    }

    dispatchValidatedRequest(connection, std::move(request), context, chat_request);
}

void ProxyServer::runDistributedPreflight(
    const nebula::net::TcpConnectionPtr& connection,
    infergate::http::HttpRequest request,
    const std::shared_ptr<RequestContext>& context,
    infergate::openai::ChatCompletionRequest chat_request,
    std::string idempotency_key, std::string idempotency_fingerprint,
    std::string rate_limit_subject) {
    connection->loop()->assertInLoopThread();
    if (!redis_blocking_executor_) {
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 503, "Redis blocking executor is not initialized", "backend_error",
                  "redis_executor_unavailable", context->requestId(), request.keep_alive);
        logCompletion(context, "redis_executor_unavailable=true");
        if (const auto session = sessionFor(connection)) {
            clearActiveRequest(*session);
        }
        return;
    }

    const std::weak_ptr<nebula::net::TcpConnection> weak_connection = connection;
    const bool request_keep_alive = request.keep_alive;
    const auto lifetime = lifetime_alive_;
    const bool submitted = redis_blocking_executor_->submit(
        [this, lifetime, weak_connection, request = std::move(request), context,
         chat_request = std::move(chat_request), idempotency_key = std::move(idempotency_key),
         idempotency_fingerprint = std::move(idempotency_fingerprint),
         rate_limit_subject = std::move(rate_limit_subject)]() mutable {
            nebula::base::Status status = nebula::base::Status::okStatus();
            std::string error_stage;
            bool rate_allowed = true;
            std::optional<infergate::security::IdempotencyDecision> decision;

            if (redis_rate_limiter_) {
                auto allowed = redis_rate_limiter_->allow(rate_limit_subject);
                if (!allowed.ok()) {
                    status = allowed.status();
                    error_stage = "rate_limit";
                } else {
                    rate_allowed = allowed.value();
                }
            }
            // Order matters: only touch the idempotency store once the request
            // has passed the rate limiter. Otherwise a rate-limited burst would
            // still burn attempt-sequence numbers and leave RUNNING leases to
            // expire for requests that never reached a backend.
            if (status.ok() && rate_allowed && redis_idempotency_store_ &&
                !idempotency_key.empty()) {
                auto distributed = redis_idempotency_store_->begin(
                    idempotency_key, idempotency_fingerprint);
                if (!distributed.ok()) {
                    status = distributed.status();
                    error_stage = "idempotency";
                } else {
                    decision = std::move(distributed.value());
                }
            }

            if (const auto locked = weak_connection.lock()) {
                locked->loop()->queueInLoop(
                    [this, lifetime, locked, request = std::move(request), context,
                     chat_request = std::move(chat_request),
                     idempotency_key = std::move(idempotency_key),
                     idempotency_fingerprint = std::move(idempotency_fingerprint),
                     status = std::move(status), error_stage = std::move(error_stage),
                     rate_allowed, decision = std::move(decision)]() mutable {
                        if (!lifetime->load(std::memory_order_acquire)) return;
                        continueAfterDistributedPreflight(
                            locked, std::move(request), context, std::move(chat_request),
                            std::move(idempotency_key), std::move(idempotency_fingerprint),
                            std::move(status), std::move(error_stage), rate_allowed,
                            std::move(decision));
                    });
                return;
            }

            if (decision.has_value() &&
                decision->kind == infergate::security::IdempotencyDecisionKind::kStarted &&
                redis_idempotency_store_) {
                (void)redis_idempotency_store_->abort(idempotency_key,
                                                      idempotency_fingerprint,
                                                      decision->attempt_id);
            }
        });

    if (!submitted) {
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 503, "Redis blocking executor queue is full", "backend_error",
                  "redis_executor_overloaded", context->requestId(), request_keep_alive);
        logCompletion(context, "redis_executor_overloaded=true");
        if (const auto session = sessionFor(connection)) {
            clearActiveRequest(*session);
        }
    }
}

void ProxyServer::continueAfterDistributedPreflight(
    const nebula::net::TcpConnectionPtr& connection,
    infergate::http::HttpRequest request,
    const std::shared_ptr<RequestContext>& context,
    infergate::openai::ChatCompletionRequest chat_request,
    std::string idempotency_key, std::string idempotency_fingerprint,
    nebula::base::Status status, std::string error_stage, bool rate_allowed,
    std::optional<infergate::security::IdempotencyDecision> decision) {
    connection->loop()->assertInLoopThread();
    ConnectionSession* session = findActiveSession(connection, context);
    if (session == nullptr || !connection->connected()) {
        if (decision.has_value() &&
            decision->kind == infergate::security::IdempotencyDecisionKind::kStarted &&
            redis_blocking_executor_ && redis_idempotency_store_) {
            (void)redis_blocking_executor_->submit(
                [this, key = std::move(idempotency_key),
                 fingerprint = std::move(idempotency_fingerprint),
                 attempt_id = decision->attempt_id] {
                    (void)redis_idempotency_store_->abort(key, fingerprint, attempt_id);
                });
        }
        context->finishOnce(RequestState::kCancelled);
        return;
    }

    if (!status.ok()) {
        context->finishOnce(RequestState::kRejected);
        const bool rate_error = error_stage == "rate_limit";
        sendError(connection, 503,
                  std::string(rate_error ? "Redis distributed rate limiting is unavailable: "
                                         : "Redis distributed idempotency is unavailable: ") + status.message(),
                  "backend_error",
                  rate_error ? "redis_rate_limit_unavailable"
                             : "redis_idempotency_unavailable",
                  context->requestId(), request.keep_alive);
        logCompletion(context, rate_error ? "redis_rate_limit_error=true"
                                          : "redis_idempotency_error=true");
        clearActiveRequest(*session);
        return;
    }
    if (!rate_allowed) {
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 429, "Distributed request rate limit exceeded", "rate_limit_error",
                  "distributed_rate_limit_exceeded", context->requestId(), request.keep_alive);
        logCompletion(context, "distributed_rate_limited=true");
        clearActiveRequest(*session);
        return;
    }
    if (decision.has_value() &&
        !applyIdempotencyDecision(connection, context, request, *decision,
                                  std::move(idempotency_key),
                                  std::move(idempotency_fingerprint))) {
        return;
    }

    dispatchValidatedRequest(connection, std::move(request), context, chat_request);
}

bool ProxyServer::applyIdempotencyDecision(
    const nebula::net::TcpConnectionPtr& connection,
    const std::shared_ptr<RequestContext>& context,
    const infergate::http::HttpRequest& request,
    const infergate::security::IdempotencyDecision& decision,
    std::string idempotency_key, std::string idempotency_fingerprint) {
    connection->loop()->assertInLoopThread();
    ConnectionSession* session = findActiveSession(connection, context);
    if (session == nullptr) return false;

    if (decision.kind == infergate::security::IdempotencyDecisionKind::kConflict) {
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 409, "The same Idempotency-Key was used for a different request payload",
                  "invalid_request_error", "idempotency_key_conflict",
                  context->requestId(), request.keep_alive);
        logCompletion(context, "idempotency_conflict=true");
        clearActiveRequest(*session);
        return false;
    }
    if (decision.kind == infergate::security::IdempotencyDecisionKind::kInProgress) {
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 409, "The same idempotent request is still in progress; retry later",
                  "invalid_request_error", "idempotency_in_progress",
                  context->requestId(), request.keep_alive);
        logCompletion(context, "idempotency_in_progress=true");
        clearActiveRequest(*session);
        return false;
    }
    if (decision.kind == infergate::security::IdempotencyDecisionKind::kOverloaded) {
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 503, "Idempotency store is at capacity with active requests",
                  "backend_error", "idempotency_store_overloaded",
                  context->requestId(), request.keep_alive);
        logCompletion(context, "idempotency_overloaded=true");
        clearActiveRequest(*session);
        return false;
    }
    if (decision.kind == infergate::security::IdempotencyDecisionKind::kReplay) {
        if (!decision.response.has_value()) {
            context->finishOnce(RequestState::kFailed);
            sendError(connection, 500, "Idempotency cache is missing the response payload", "backend_error",
                      "invalid_idempotency_state", context->requestId(), request.keep_alive);
            logCompletion(context, "invalid_idempotency_state=true");
            clearActiveRequest(*session);
            return false;
        }
        context->finishOnce(RequestState::kCompleted);
        sendJson(connection, decision.response->status_code, decision.response->body,
                 request.keep_alive, context->requestId());
        logCompletion(context, "idempotency_replay=true");
        clearActiveRequest(*session);
        return false;
    }

    session->idempotency_key = std::move(idempotency_key);
    session->idempotency_fingerprint = std::move(idempotency_fingerprint);
    session->idempotency_attempt_id = decision.attempt_id;
    return true;
}

void ProxyServer::dispatchValidatedRequest(
    const nebula::net::TcpConnectionPtr& connection,
    infergate::http::HttpRequest request,
    const std::shared_ptr<RequestContext>& context,
    const infergate::openai::ChatCompletionRequest& chat_request) {
    connection->loop()->assertInLoopThread();
    if (options_.use_scheduler) {
        const std::size_t estimated_input_tokens =
            infergate::openai::estimateInputTokens(chat_request);
        const std::size_t max_output_tokens = static_cast<std::size_t>(
            chat_request.max_tokens.value_or(1024));
        const std::string prefix_cache_key =
            infergate::openai::prefixCacheKey(chat_request);
        scheduleRequest(connection, std::move(request), context, chat_request.model,
                        chat_request.stream, estimated_input_tokens,
                        max_output_tokens, chat_request.requires_tools,
                        prefix_cache_key,
                        infergate::openai::prefixCacheBlocks(chat_request));
    } else if (chat_request.stream) {
        handleStreamingRequest(connection, std::move(request), context,
                               direct_backend_client_);
    } else {
        handleBufferedRequest(connection, std::move(request), context,
                              direct_backend_client_);
    }
}

void ProxyServer::scheduleRequest(
    const nebula::net::TcpConnectionPtr& connection,
    infergate::http::HttpRequest request,
    const std::shared_ptr<RequestContext>& context, std::string model,
    bool streaming, std::size_t estimated_input_tokens,
    std::size_t max_output_tokens, bool requires_tools,
    std::string prefix_cache_key,
    std::vector<std::uint64_t> prefix_blocks) {
    (void)context->transitionTo(RequestState::kDispatching);
    const std::weak_ptr<nebula::net::TcpConnection> weak_connection = connection;
    infergate::scheduler::PickRequest pick_request{std::move(model),
                                                    context->requestId()};
    pick_request.estimated_input_tokens = estimated_input_tokens;
    pick_request.max_output_tokens = max_output_tokens;
    pick_request.requires_streaming = streaming;
    pick_request.requires_tools = requires_tools;
    pick_request.prefix_cache_key = std::move(prefix_cache_key);
    pick_request.prefix_blocks = std::move(prefix_blocks);
    const auto lifetime = lifetime_alive_;
    const auto scheduler_client = scheduler_client_;
    scheduler_client_->pickEndpoint(
        std::move(pick_request),
        [this, lifetime, scheduler_client, weak_connection, request = std::move(request), context,
         streaming](nebula::base::Result<infergate::scheduler::PickResult> result) mutable {
            if (const auto locked = weak_connection.lock()) {
                locked->loop()->queueInLoop(
                    [this, lifetime, locked, request = std::move(request), context, streaming,
                     result = std::move(result)]() mutable {
                        if (!lifetime->load(std::memory_order_acquire)) return;
                        onEndpointSelected(locked, std::move(request), context,
                                           streaming, std::move(result));
                    });
            } else if (result.ok()) {
                scheduler_client->reportCompletion(result.value(), false,
                                                   std::nullopt,
                                                   "client_disconnected");
            }
        });
}

void ProxyServer::onEndpointSelected(
    const nebula::net::TcpConnectionPtr& connection,
    infergate::http::HttpRequest request,
    const std::shared_ptr<RequestContext>& context, bool streaming,
    nebula::base::Result<infergate::scheduler::PickResult> result) {
    connection->loop()->assertInLoopThread();
    ConnectionSession* session = findActiveSession(connection, context);
    if (session == nullptr || !connection->connected()) {
        if (result.ok()) {
            scheduler_client_->reportCompletion(result.value(), false,
                                                 std::nullopt,
                                                 "client_disconnected");
        }
        return;
    }
    if (!result.ok()) {
        context->finishOnce(RequestState::kFailed);
        sendError(connection, 503,
                  "Scheduler could not select an available backend: " + result.status().message(),
                  "backend_error", "no_available_backend",
                  context->requestId(), request.keep_alive);
        logCompletion(context, "scheduler_pick_failed=true");
        clearActiveRequest(*session);
        return;
    }

    context->setSchedulingAssignment(result.value().backend_id,
                                     result.value().lease_id,
                                     result.value().degraded ||
                                         result.value().local_fallback,
                                     result.value().prefix_affinity);
    session->scheduler_pick = result.value();
    auto backend_client = getOrCreateBackendClient(result.value());
    if (scheduler_client_) {
        infergate::scheduler::BackendTelemetryReport telemetry;
        telemetry.backend_id = result.value().backend_id;
        telemetry.queue_depth = backend_client->queuedRequestCount();
        scheduler_client_->reportTelemetry(std::move(telemetry));
    }
    if (streaming) {
        handleStreamingRequest(connection, std::move(request), context,
                               backend_client);
    } else {
        handleBufferedRequest(connection, std::move(request), context,
                              backend_client);
    }
}

void ProxyServer::handleBufferedRequest(
    const nebula::net::TcpConnectionPtr& connection,
    infergate::http::HttpRequest request,
    const std::shared_ptr<RequestContext>& context,
    const std::shared_ptr<infergate::backend::BackendConnectionPool>& backend_client) {
    (void)context->transitionTo(RequestState::kDispatching);
    infergate::http::HeaderMap headers;
    headers["x-request-id"] = context->requestId();
    // Only an explicitly idempotent request may be replayed after a 5xx; keep
    // a copy of the body for that one retry (see finishBackendRequest).
    if (const auto session = sessionFor(connection); session && !session->idempotency_key.empty()) {
        session->retry_body = request.body;
    }
    const std::weak_ptr<nebula::net::TcpConnection> weak_connection = connection;
    const auto lifetime = lifetime_alive_;
    auto handle = backend_client->post(
        "/v1/chat/completions", request.body, std::move(headers),
        [this, lifetime, weak_connection, context, keep_alive = request.keep_alive](
            nebula::base::Result<infergate::http::HttpResponse> result) mutable {
            if (const auto locked = weak_connection.lock()) {
                locked->loop()->queueInLoop(
                    [this, lifetime, locked, context, keep_alive,
                     result = std::move(result)]() mutable {
                        if (!lifetime->load(std::memory_order_acquire)) return;
                        finishBackendRequest(locked, context, keep_alive,
                                             std::move(result));
                    });
            } else {
                context->finishOnce(RequestState::kCancelled);
            }
        });
    if (const auto session = sessionFor(connection)) {
        session->backend_request = std::move(handle);
    } else if (handle) {
        handle->cancel();
    }
}

void ProxyServer::retryBufferedRequestOnce(
    const nebula::net::TcpConnectionPtr& connection,
    const std::shared_ptr<RequestContext>& context, bool request_keep_alive) {
    connection->loop()->assertInLoopThread();
    ConnectionSession* session = findActiveSession(connection, context);
    if (session == nullptr || !session->scheduler_pick.has_value() ||
        session->retry_body.empty()) {
        return;
    }
    session->retry_consumed = true;
    auto backend_client = getOrCreateBackendClient(session->scheduler_pick.value());
    infergate::http::HeaderMap headers;
    headers["x-request-id"] = context->requestId();
    headers["x-infergate-retry"] = "1";
    const std::weak_ptr<nebula::net::TcpConnection> weak_connection = connection;
    const auto lifetime = lifetime_alive_;
    auto handle = backend_client->post(
        "/v1/chat/completions", session->retry_body, std::move(headers),
        [this, lifetime, weak_connection, context, request_keep_alive](
            nebula::base::Result<infergate::http::HttpResponse> result) mutable {
            if (const auto locked = weak_connection.lock()) {
                locked->loop()->queueInLoop(
                    [this, lifetime, locked, context, request_keep_alive,
                     result = std::move(result)]() mutable {
                        if (!lifetime->load(std::memory_order_acquire)) return;
                        finishBackendRequest(locked, context, request_keep_alive,
                                             std::move(result));
                    });
            } else {
                context->finishOnce(RequestState::kCancelled);
            }
        });
    session->backend_request = std::move(handle);
    // Not logCompletion(): that increments the terminal-state counters, and
    // this request is still running. The retry itself is the log line.
    if (options_.console_access_log) {
        std::ostringstream line;
        line << "request_id=" << context->requestId()
             << " backend_retry=1 reason=backend_5xx\n";
        std::cout << line.str();
    }
}

void ProxyServer::handleStreamingRequest(
    const nebula::net::TcpConnectionPtr& connection,
    infergate::http::HttpRequest request,
    const std::shared_ptr<RequestContext>& context,
    const std::shared_ptr<infergate::backend::BackendConnectionPool>& backend_client) {
    (void)context->transitionTo(RequestState::kDispatching);
    const auto session_ptr = sessionFor(connection);
    if (!session_ptr) {
        context->finishOnce(RequestState::kCancelled);
        return;
    }
    ConnectionSession& session = *session_ptr;
    session.sse_parser = std::make_unique<infergate::http::SseParser>();
    session.response_started = false;
    session.done_seen = false;

    infergate::http::HeaderMap headers;
    headers["x-request-id"] = context->requestId();
    const std::weak_ptr<nebula::net::TcpConnection> weak_connection = connection;
    infergate::backend::HttpBackendClient::StreamCallbacks callbacks;
    const auto lifetime = lifetime_alive_;
    callbacks.on_headers =
        [this, lifetime, weak_connection, context](infergate::http::HttpResponse response) mutable {
            if (const auto locked = weak_connection.lock()) {
                locked->loop()->queueInLoop(
                    [this, lifetime, locked, context, response = std::move(response)]() mutable {
                        if (!lifetime->load(std::memory_order_acquire)) return;
                        onBackendStreamHeaders(locked, context, std::move(response));
                    });
            }
        };
    callbacks.on_body = [this, lifetime, weak_connection, context](std::string body) mutable {
        if (const auto locked = weak_connection.lock()) {
            locked->loop()->queueInLoop(
                [this, lifetime, locked, context, body = std::move(body)]() mutable {
                    if (!lifetime->load(std::memory_order_acquire)) return;
                    onBackendStreamBody(locked, context, std::move(body));
                });
        }
    };
    callbacks.on_complete = [this, lifetime, weak_connection, context](nebula::base::Status status) {
        if (const auto locked = weak_connection.lock()) {
            locked->loop()->queueInLoop(
                [this, lifetime, locked, context, status = std::move(status)]() mutable {
                    if (!lifetime->load(std::memory_order_acquire)) return;
                    onBackendStreamComplete(locked, context, std::move(status));
                });
        } else {
            context->finishOnce(RequestState::kCancelled);
        }
    };

    session.backend_request = backend_client->postStream(
        "/v1/chat/completions", request.body, std::move(headers), std::move(callbacks));
}


}  // namespace infergate::proxy
