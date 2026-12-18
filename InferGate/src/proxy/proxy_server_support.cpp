#include "infergate/proxy/proxy_server.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <sstream>
#include <utility>
#include <vector>

#include "infergate/backend/backend_connection_pool.h"
#include "infergate/backend/http_backend_client.h"
#include "infergate/http/http_message.h"
#include "infergate/json/value.h"
#include "infergate/openai/chat_completion.h"
#include "infergate/scheduler/scheduler_client.h"
#include "nebula/net/event_loop.h"
#include "nebula/net/tcp_connection.h"

namespace infergate::proxy {

void ProxyServer::cancelSessionRequest(ConnectionSession& session,
                                       RequestState state,
                                       std::string_view reason) {
    if (!session.active_context) {
        return;
    }
    const auto context = session.active_context;
    const auto request_handle = session.backend_request;
    context->finishOnce(state);
    {
        // Single << call: see logCompletion for why chained << from
        // concurrent IO threads corrupts the line.
        std::ostringstream line;
        line << "request_id=" << context->requestId()
             << " state=" << requestStateName(context->state())
             << " reason=" << reason << '\n';
        std::cout << line.str();
    }
    reportSchedulerCompletion(session, context, false,
                              state == RequestState::kCancelled
                                  ? "client_cancelled"
                                  : "request_terminated");
    clearActiveRequest(session);
    if (request_handle) {
        request_handle->cancel();
    }
}

void ProxyServer::reportSchedulerCompletion(
    ConnectionSession& session, const std::shared_ptr<RequestContext>& context,
    bool success, std::string error_type) {
    if (!scheduler_client_ || !session.scheduler_pick.has_value()) {
        return;
    }
    // "Client disconnect is not backend failure". When the gateway itself
    // terminates a request because the *client* went away or stopped reading,
    // the backend was still serving it correctly. Charging those outcomes to the per-backend EWMA error rate
    // (weight 2.0 in backendSchedulingScore) would make a burst of impatient
    // mobile clients push healthy GPUs into the circuit-breaker. Report a
    // neutral success to the scheduler while keeping the real error_type for
    // telemetry/CompletionReport consumers. The scheduler reads that
    // error_type and withholds the prefix-chain learning for these outcomes
    // (see SchedulerCore::completeLease), so "neutral for health" does not
    // become "treated as a confirmed prefill".
    const bool client_side_termination = error_type == "client_cancelled" ||
                                         error_type == "slow_client" ||
                                         error_type == "request_terminated";
    std::optional<std::uint64_t> ttft_ms;
    if (const auto ttft = context->gatewayTtft()) {
        ttft_ms = static_cast<std::uint64_t>(ttft->count());
    }
    scheduler_client_->reportCompletion(*session.scheduler_pick,
                                        success || client_side_termination, ttft_ms,
                                        std::move(error_type));
    // 这里只负责 Scheduler lease/completion 生命周期。认证主体与幂等状态必须保留到
    // clearActiveRequest()：失败/取消路径需要先 abort RUNNING 幂等记录，再清理 session。
    session.scheduler_pick.reset();
}

std::shared_ptr<infergate::backend::BackendConnectionPool>
ProxyServer::getOrCreateBackendClient(
    const infergate::scheduler::PickResult& pick) {
    const std::string key = pick.backend_id + "@" + pick.endpoint;
    std::vector<std::shared_ptr<infergate::backend::BackendConnectionPool>> retired_clients;
    std::shared_ptr<infergate::backend::BackendConnectionPool> client;
    {
        std::lock_guard lock(backend_clients_mutex_);
        ++backend_client_use_clock_;

        const auto iterator = backend_clients_.find(key);
        if (iterator != backend_clients_.end()) {
            iterator->second.last_used = backend_client_use_clock_;
            return iterator->second.client;
        }

        // Endpoint membership may change after scheduler reloads. Retain a bounded
        // cache and prefer evicting an idle least-recently-used pool. If all pools
        // are busy, temporary overflow is allowed rather than interrupting an
        // in-flight request; the next request trims newly idle stale entries.
        //
        // Keep an owning reference to every evicted pool until after the cache
        // mutex is released. If the cache held the final reference, destruction
        // can synchronously stop EventLoops; doing that while holding the global
        // cache mutex would turn eviction into a long critical section.
        const std::size_t capacity =
            std::max<std::size_t>(1U, options_.backend_pool_cache_capacity);
        while (backend_clients_.size() >= capacity) {
            auto victim = backend_clients_.end();
            for (auto candidate = backend_clients_.begin();
                 candidate != backend_clients_.end(); ++candidate) {
                if (candidate->second.client->queuedRequestCount() != 0U) {
                    continue;
                }
                if (victim == backend_clients_.end() ||
                    candidate->second.last_used < victim->second.last_used) {
                    victim = candidate;
                }
            }
            if (victim == backend_clients_.end()) {
                break;
            }
            retired_clients.push_back(std::move(victim->second.client));
            backend_clients_.erase(victim);
        }

        client = infergate::backend::BackendConnectionPool::create(
            pick.host, pick.port, options_.backend_connections_per_endpoint, 64U,
            options_.backend_request_timeout, options_.backend_io_threads);
        client->start();
        backend_clients_.emplace(
            key, BackendClientCacheEntry{client, backend_client_use_clock_});
    }
    // retired_clients is intentionally destroyed outside backend_clients_mutex_.
    return client;
}

void ProxyServer::clearActiveRequest(ConnectionSession& session) {
    if (session.busy) {
        // release: pairs with the acquire-load in activeRequestCount() so the
        // drain timer observes the decrement (and everything before it) as soon
        // as it is visible, without a torn read on the quit decision.
        active_requests_.fetch_sub(1U, std::memory_order_release);
    }
    if (!session.idempotency_key.empty()) {
        if (redis_idempotency_store_) {
            const std::string key = session.idempotency_key;
            const std::string fingerprint = session.idempotency_fingerprint;
            const std::string attempt_id = session.idempotency_attempt_id;
            const bool submitted = redis_blocking_executor_ &&
                redis_blocking_executor_->submit([this, key, fingerprint, attempt_id] {
                    const auto status = redis_idempotency_store_->abort(key, fingerprint, attempt_id);
                    if (!status.ok()) {
                        std::cerr << "Redis idempotency abort failed: " << status.toString() << '\n';
                    }
                });
            if (!submitted) {
                std::cerr << "Redis idempotency abort was not submitted: blocking executor overloaded\n";
            }
        } else {
            idempotency_store_.abort(session.idempotency_key,
                                     session.idempotency_fingerprint,
                                     session.idempotency_attempt_id);
        }
    }
    session.busy = false;
    session.response_started = false;
    session.done_seen = false;
    session.active_context.reset();
    session.backend_request.reset();
    session.sse_parser.reset();
    session.scheduler_pick.reset();
    session.principal.reset();
    session.idempotency_key.clear();
    session.idempotency_fingerprint.clear();
    session.idempotency_attempt_id.clear();
    session.retry_body.clear();
    session.retry_body.shrink_to_fit();
    session.retry_consumed = false;
}

std::shared_ptr<ProxyServer::ConnectionSession> ProxyServer::sessionFor(
    const nebula::net::TcpConnectionPtr& connection) const {
    if (!connection) return nullptr;
    return connection->context<ConnectionSession>();
}

ProxyServer::ConnectionSession* ProxyServer::findActiveSession(
    const nebula::net::TcpConnectionPtr& connection,
    const std::shared_ptr<RequestContext>& context) {
    const auto session = sessionFor(connection);
    if (!session || session->active_context != context) return nullptr;
    return session.get();
}

void ProxyServer::sendJson(const nebula::net::TcpConnectionPtr& connection,
                           int status_code, std::string body, bool keep_alive,
                           std::string request_id) {
    infergate::http::HttpResponse response;
    response.status_code = status_code;
    response.reason = infergate::http::reasonPhrase(status_code);
    response.keep_alive = keep_alive;
    response.headers["content-type"] = "application/json; charset=utf-8";
    response.headers["x-request-id"] = std::move(request_id);
    response.body = std::move(body);
    connection->send(infergate::http::serializeResponse(response));
    if (!keep_alive) {
        connection->shutdown();
    }
}

void ProxyServer::sendError(const nebula::net::TcpConnectionPtr& connection,
                            int status_code, std::string message,
                            std::string type, std::string code,
                            std::string request_id, bool keep_alive) {
    const std::string body = infergate::openai::makeErrorResponse(
        std::move(message), std::move(type), std::move(code), request_id);
    sendJson(connection, status_code, body, keep_alive, std::move(request_id));
}

void ProxyServer::logCompletion(
    const std::shared_ptr<RequestContext>& context, std::string_view extra) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - context->arrivalTime());
    switch (context->state()) {
        case RequestState::kCompleted:
            completed_requests_.fetch_add(1U, std::memory_order_relaxed);
            break;
        case RequestState::kRejected:
            rejected_requests_.fetch_add(1U, std::memory_order_relaxed);
            break;
        case RequestState::kCancelled:
            cancelled_requests_.fetch_add(1U, std::memory_order_relaxed);
            break;
        case RequestState::kTimedOut:
            timed_out_requests_.fetch_add(1U, std::memory_order_relaxed);
            break;
        case RequestState::kFailed:
            failed_requests_.fetch_add(1U, std::memory_order_relaxed);
            break;
        case RequestState::kAccepted:
        case RequestState::kQueued:
        case RequestState::kDispatching:
        case RequestState::kRunning:
        case RequestState::kStreaming:
            break;
    }
    if (const auto ttft = context->gatewayTtft()) {
        const auto ttft_ms =
            static_cast<std::uint64_t>(std::max<std::int64_t>(0, ttft->count()));
        ttft_observations_.fetch_add(1U, std::memory_order_relaxed);
        ttft_milliseconds_sum_.fetch_add(ttft_ms, std::memory_order_relaxed);
        constexpr std::array<std::uint64_t, 6> kTtftBucketUpperBoundsMs{
            25U, 50U, 100U, 250U, 500U, 1000U};
        for (std::size_t i = 0; i < kTtftBucketUpperBoundsMs.size(); ++i) {
            if (ttft_ms <= kTtftBucketUpperBoundsMs[i]) {
                ttft_milliseconds_buckets_[i].fetch_add(1U, std::memory_order_relaxed);
            }
        }
        ttft_milliseconds_buckets_.back().fetch_add(1U, std::memory_order_relaxed);
    }
    // A non-empty backend_id means the request reached a scheduling decision
    // (remote pick or local fallback); requests that never got there -- 4xx at
    // the parser, scheduler_pick_failed, client disconnect before dispatch --
    // have no affinity to report and must stay out of the denominator.
    // Affinity is accumulated as integer thousandths (0..1000) rather than in
    // a std::atomic<double>: integral fetch_add is lock-free on every target
    // we ship, and rendering the sum needs no float formatting decisions.
    // lround rounds to nearest; the clamp guarantees the result fits.
    const std::string scheduled_backend_id = context->backendId();
    if (!scheduled_backend_id.empty()) {
        const double affinity = context->prefixAffinity();
        const auto affinity_millis = static_cast<std::uint64_t>(
            std::lround(std::clamp(affinity, 0.0, 1.0) * 1000.0));
        prefix_affinity_observations_.fetch_add(1U, std::memory_order_relaxed);
        prefix_affinity_sum_millis_.fetch_add(affinity_millis,
                                               std::memory_order_relaxed);
        constexpr std::array<std::uint64_t, 4> kAffinityBucketUpperBoundsMillis{
            250U, 500U, 750U, 1000U};
        for (std::size_t i = 0; i < kAffinityBucketUpperBoundsMillis.size(); ++i) {
            if (affinity_millis <= kAffinityBucketUpperBoundsMillis[i]) {
                prefix_affinity_buckets_[i].fetch_add(1U, std::memory_order_relaxed);
            }
        }
        prefix_affinity_buckets_.back().fetch_add(1U, std::memory_order_relaxed);
        if (affinity > 0.0) {
            prefix_cache_hits_total_.fetch_add(1U, std::memory_order_relaxed);
            if (affinity >= 1.0) {
                prefix_cache_full_hits_total_.fetch_add(1U, std::memory_order_relaxed);
            }
        }
    }
    if (options_.console_access_log) {
        // Build the whole line first, then emit it with a single << call.
        // logCompletion runs on whichever frontend IO thread owns the
        // connection (frontend_io_threads > 1), and operator<< only makes
        // each individual call atomic -- chained << from two threads
        // interleaves mid-line and corrupts the log.
        std::ostringstream line;
        line << "request_id=" << context->requestId()
             << " state=" << requestStateName(context->state())
             << " latency_ms=" << elapsed.count();
        if (const auto ttft = context->gatewayTtft()) {
            line << " gateway_ttft_ms=" << ttft->count();
        }
        line << " output_events=" << context->outputEventCount();
        if (!scheduled_backend_id.empty()) {
            line << " backend_id=" << scheduled_backend_id
                 << " degraded="
                 << (context->degradedScheduling() ? "true" : "false")
                 << " affinity=" << context->prefixAffinity();
        }
        if (!extra.empty()) {
            line << ' ' << extra;
        }
        line << '\n';
        std::cout << line.str();
    }

    if (telemetry_pipeline_) {
        infergate::telemetry::TelemetryEvent event;
        event.timestamp_unix_ms = infergate::telemetry::unixTimeMilliseconds();
        event.request_id = context->requestId();
        event.trace = infergate::telemetry::TraceContext::generate();
        event.state = std::string(requestStateName(context->state()));
        event.latency_ms = static_cast<std::uint64_t>(elapsed.count() < 0 ? 0 : elapsed.count());
        if (const auto ttft = context->gatewayTtft()) {
            event.ttft_ms = static_cast<std::uint64_t>(ttft->count() < 0 ? 0 : ttft->count());
        }
        event.output_events = context->outputEventCount();
        event.backend_id = context->backendId();
        event.degraded = context->degradedScheduling();
        event.extra = std::string(extra);
        (void)telemetry_pipeline_->emit(std::move(event));
    }
}

std::string ProxyServer::prometheusMetrics() const {
    std::size_t cached_backend_pools = 0U;
    std::size_t queued_backend_requests = 0U;
    {
        std::lock_guard lock(backend_clients_mutex_);
        cached_backend_pools = backend_clients_.size();
        for (const auto& [key, entry] : backend_clients_) {
            (void)key;
            queued_backend_requests += entry.client->queuedRequestCount();
        }
    }
    if (direct_backend_client_) {
        ++cached_backend_pools;
        queued_backend_requests += direct_backend_client_->queuedRequestCount();
    }

    const std::size_t redis_queue_depth =
        redis_blocking_executor_ ? redis_blocking_executor_->queued() : 0U;
    const std::uint64_t telemetry_dropped =
        telemetry_pipeline_ ? telemetry_pipeline_->dropped() : 0U;
    const std::uint64_t telemetry_errors =
        telemetry_pipeline_ ? telemetry_pipeline_->errors() : 0U;

    std::ostringstream out;
    out << "# HELP infergate_requests_total Requests accepted by the proxy HTTP parser.\n"
        << "# TYPE infergate_requests_total counter\n"
        << "infergate_requests_total "
        << requests_total_.load(std::memory_order_relaxed) << '\n'
        << "# TYPE infergate_requests_active gauge\n"
        << "infergate_requests_active "
        << active_requests_.load(std::memory_order_relaxed) << '\n'
        << "# HELP infergate_draining 1 once SIGTERM/SIGINT drain has started.\n"
        << "# TYPE infergate_draining gauge\n"
        << "infergate_draining " << (draining() ? 1 : 0) << '\n'
        << "# TYPE infergate_requests_completed_total counter\n"
        << "infergate_requests_completed_total "
        << completed_requests_.load(std::memory_order_relaxed) << '\n'
        << "# TYPE infergate_requests_rejected_total counter\n"
        << "infergate_requests_rejected_total "
        << rejected_requests_.load(std::memory_order_relaxed) << '\n'
        << "# TYPE infergate_requests_failed_total counter\n"
        << "infergate_requests_failed_total "
        << failed_requests_.load(std::memory_order_relaxed) << '\n'
        << "# TYPE infergate_requests_cancelled_total counter\n"
        << "infergate_requests_cancelled_total "
        << cancelled_requests_.load(std::memory_order_relaxed) << '\n'
        << "# TYPE infergate_requests_timed_out_total counter\n"
        << "infergate_requests_timed_out_total "
        << timed_out_requests_.load(std::memory_order_relaxed) << '\n'
        << "# HELP infergate_ttft_milliseconds Gateway time to first token in milliseconds.\n"
        << "# TYPE infergate_ttft_milliseconds histogram\n"
        << "infergate_ttft_milliseconds_bucket{le=\"25\"} "
        << ttft_milliseconds_buckets_[0].load(std::memory_order_relaxed) << '\n'
        << "infergate_ttft_milliseconds_bucket{le=\"50\"} "
        << ttft_milliseconds_buckets_[1].load(std::memory_order_relaxed) << '\n'
        << "infergate_ttft_milliseconds_bucket{le=\"100\"} "
        << ttft_milliseconds_buckets_[2].load(std::memory_order_relaxed) << '\n'
        << "infergate_ttft_milliseconds_bucket{le=\"250\"} "
        << ttft_milliseconds_buckets_[3].load(std::memory_order_relaxed) << '\n'
        << "infergate_ttft_milliseconds_bucket{le=\"500\"} "
        << ttft_milliseconds_buckets_[4].load(std::memory_order_relaxed) << '\n'
        << "infergate_ttft_milliseconds_bucket{le=\"1000\"} "
        << ttft_milliseconds_buckets_[5].load(std::memory_order_relaxed) << '\n'
        << "infergate_ttft_milliseconds_bucket{le=\"+Inf\"} "
        << ttft_milliseconds_buckets_[6].load(std::memory_order_relaxed) << '\n'
        << "infergate_ttft_milliseconds_sum "
        << ttft_milliseconds_sum_.load(std::memory_order_relaxed) << '\n'
        << "infergate_ttft_milliseconds_count "
        << ttft_observations_.load(std::memory_order_relaxed) << '\n'
        << "# HELP infergate_prefix_affinity Fraction of the request's prefix"
           " blocks the chosen backend already held, per scheduled request.\n"
        << "# TYPE infergate_prefix_affinity histogram\n"
        << "infergate_prefix_affinity_bucket{le=\"0.25\"} "
        << prefix_affinity_buckets_[0].load(std::memory_order_relaxed) << '\n'
        << "infergate_prefix_affinity_bucket{le=\"0.5\"} "
        << prefix_affinity_buckets_[1].load(std::memory_order_relaxed) << '\n'
        << "infergate_prefix_affinity_bucket{le=\"0.75\"} "
        << prefix_affinity_buckets_[2].load(std::memory_order_relaxed) << '\n'
        << "infergate_prefix_affinity_bucket{le=\"1\"} "
        << prefix_affinity_buckets_[3].load(std::memory_order_relaxed) << '\n'
        << "infergate_prefix_affinity_bucket{le=\"+Inf\"} "
        << prefix_affinity_buckets_[4].load(std::memory_order_relaxed) << '\n'
        << "infergate_prefix_affinity_sum "
        << static_cast<double>(
               prefix_affinity_sum_millis_.load(std::memory_order_relaxed)) / 1000.0
        << '\n'
        << "infergate_prefix_affinity_count "
        << prefix_affinity_observations_.load(std::memory_order_relaxed) << '\n'
        << "# HELP infergate_prefix_cache_hits_total Scheduled requests whose"
           " chosen backend held any part of the prompt prefix (affinity > 0).\n"
        << "# TYPE infergate_prefix_cache_hits_total counter\n"
        << "infergate_prefix_cache_hits_total "
        << prefix_cache_hits_total_.load(std::memory_order_relaxed) << '\n'
        << "# HELP infergate_prefix_cache_full_hits_total Scheduled requests"
           " whose prompt was entirely cached on the chosen backend (affinity = 1).\n"
        << "# TYPE infergate_prefix_cache_full_hits_total counter\n"
        << "infergate_prefix_cache_full_hits_total "
        << prefix_cache_full_hits_total_.load(std::memory_order_relaxed) << '\n'
        << "# TYPE infergate_backend_pool_cache_entries gauge\n"
        << "infergate_backend_pool_cache_entries " << cached_backend_pools << '\n'
        << "# TYPE infergate_backend_queued_requests gauge\n"
        << "infergate_backend_queued_requests " << queued_backend_requests << '\n'
        << "# TYPE infergate_redis_executor_queue_depth gauge\n"
        << "infergate_redis_executor_queue_depth " << redis_queue_depth << '\n'
        << "# TYPE infergate_telemetry_dropped_total counter\n"
        << "infergate_telemetry_dropped_total " << telemetry_dropped << '\n'
        << "# TYPE infergate_telemetry_errors_total counter\n"
        << "infergate_telemetry_errors_total " << telemetry_errors << '\n';
    return out.str();
}

std::string ProxyServer::nextRequestId() {
    return "req_" + std::to_string(next_request_id_.fetch_add(1U));
}

void ProxyServer::handlePrefixMutation(
    PrefixMutation kind,
    const nebula::net::TcpConnectionPtr& connection,
    infergate::http::HttpRequest request,
    const std::shared_ptr<RequestContext>& context, ConnectionSession& session) {
    connection->loop()->assertInLoopThread();
    (void)context->transitionTo(RequestState::kDispatching);
    const bool is_clear = kind == PrefixMutation::kClear;
    const bool is_forget = kind == PrefixMutation::kForget;
    const char* const label = is_clear    ? "prefix_clear"
                              : is_forget ? "prefix_forget"
                                          : "prefix_remember";
    const char* const verb = is_clear    ? "clear"
                             : is_forget ? "forget"
                                         : "remember";
    const std::string rejected_prefix = std::string(label) + "=true rejected=";

    auto parsed = infergate::json::parse(request.body);
    if (!parsed.ok()) {
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 400, "Invalid JSON body: " + parsed.status().message(),
                  "invalid_request_error", "invalid_json", context->requestId(),
                  request.keep_alive);
        logCompletion(context, rejected_prefix + "invalid_json");
        clearActiveRequest(session);
        return;
    }
    if (!parsed.value().isObject()) {
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 400, "Request body root must be a JSON object",
                  "invalid_request_error", "invalid_json", context->requestId(),
                  request.keep_alive);
        logCompletion(context, rejected_prefix + "invalid_json");
        clearActiveRequest(session);
        return;
    }
    const auto& object = parsed.value().asObject();

    std::string backend_id;
    if (const auto it = object.find("backend_id"); it != object.end() && it->second.isString()) {
        backend_id = it->second.asString();
    }
    if (backend_id.empty()) {
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 400, "backend_id must be a non-empty string",
                  "invalid_request_error", "invalid_request", context->requestId(),
                  request.keep_alive);
        logCompletion(context, rejected_prefix + "missing_backend_id");
        clearActiveRequest(session);
        return;
    }

    if (is_clear) {
        // Clear addresses the whole backend, not a block list. Any extra key
        // is a caller who meant forget/remember and typo'd the path: reject
        // it, because silently dropping the body would turn "fix two blocks"
        // into "forget everything this backend ever learned".
        if (object.contains("blocks") || object.contains("messages")) {
            context->finishOnce(RequestState::kRejected);
            sendError(connection, 400,
                      "Clear takes only backend_id; blocks or messages belong on "
                      "/admin/prefix/forget or /admin/prefix/remember",
                      "invalid_request_error", "invalid_request", context->requestId(),
                      request.keep_alive);
            logCompletion(context, rejected_prefix + "unexpected_blocks_or_messages");
            clearActiveRequest(session);
            return;
        }
        handlePrefixClear(connection, context, backend_id, request.keep_alive);
        return;
    }

    std::vector<std::uint64_t> blocks;
    const auto blocks_it = object.find("blocks");
    const auto messages_it = object.find("messages");
    if (blocks_it != object.end() && messages_it != object.end()) {
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 400, "Provide either blocks or messages, not both",
                  "invalid_request_error", "invalid_request", context->requestId(),
                  request.keep_alive);
        logCompletion(context, rejected_prefix + "both_blocks_and_messages");
        clearActiveRequest(session);
        return;
    }
    if (blocks_it != object.end()) {
        if (!blocks_it->second.isArray()) {
            context->finishOnce(RequestState::kRejected);
            sendError(connection, 400, "blocks must be an array of 16-hex strings",
                      "invalid_request_error", "invalid_request", context->requestId(),
                      request.keep_alive);
            logCompletion(context, rejected_prefix + "invalid_blocks");
            clearActiveRequest(session);
            return;
        }
        for (const auto& item : blocks_it->second.asArray()) {
            if (!item.isString() || item.asString().size() != 16U) {
                context->finishOnce(RequestState::kRejected);
                sendError(connection, 400, "blocks entries must be 16-character hex strings",
                          "invalid_request_error", "invalid_request", context->requestId(),
                          request.keep_alive);
                logCompletion(context, rejected_prefix + "invalid_blocks");
                clearActiveRequest(session);
                return;
            }
            std::uint64_t hash = 0U;
            for (const char c : item.asString()) {
                std::uint64_t digit;
                if (c >= '0' && c <= '9') {
                    digit = static_cast<std::uint64_t>(c - '0');
                } else if (c >= 'a' && c <= 'f') {
                    digit = static_cast<std::uint64_t>(c - 'a' + 10);
                } else if (c >= 'A' && c <= 'F') {
                    digit = static_cast<std::uint64_t>(c - 'A' + 10);
                } else {
                    context->finishOnce(RequestState::kRejected);
                    sendError(connection, 400, "blocks entries must be hexadecimal",
                              "invalid_request_error", "invalid_request",
                              context->requestId(), request.keep_alive);
                    logCompletion(context, rejected_prefix + "invalid_blocks");
                    clearActiveRequest(session);
                    return;
                }
                hash = (hash << 4U) | digit;
            }
            blocks.push_back(hash);
        }
    } else if (messages_it != object.end()) {
        // Hash the messages with the same chain the routing path uses, so an
        // operator can paste a prompt instead of computing block hashes.
        if (!messages_it->second.isArray() || messages_it->second.asArray().empty()) {
            context->finishOnce(RequestState::kRejected);
            sendError(connection, 400, "messages must be a non-empty array of {role, content}",
                      "invalid_request_error", "invalid_request", context->requestId(),
                      request.keep_alive);
            logCompletion(context, rejected_prefix + "invalid_messages");
            clearActiveRequest(session);
            return;
        }
        infergate::openai::ChatCompletionRequest chat_request;
        for (const auto& item : messages_it->second.asArray()) {
            if (!item.isObject()) {
                context->finishOnce(RequestState::kRejected);
                sendError(connection, 400, "messages entries must be objects",
                          "invalid_request_error", "invalid_request", context->requestId(),
                          request.keep_alive);
                logCompletion(context, rejected_prefix + "invalid_messages");
                clearActiveRequest(session);
                return;
            }
            const auto& message = item.asObject();
            const auto role_it = message.find("role");
            const auto content_it = message.find("content");
            if (role_it == message.end() || !role_it->second.isString() ||
                content_it == message.end() || !content_it->second.isString()) {
                context->finishOnce(RequestState::kRejected);
                sendError(connection, 400,
                          "messages entries need string fields role and content",
                          "invalid_request_error", "invalid_request", context->requestId(),
                          request.keep_alive);
                logCompletion(context, rejected_prefix + "invalid_messages");
                clearActiveRequest(session);
                return;
            }
            chat_request.messages.push_back(
                {role_it->second.asString(), content_it->second.asString()});
        }
        blocks = infergate::openai::prefixCacheBlocks(chat_request);
    }
    if (blocks.empty()) {
        context->finishOnce(RequestState::kRejected);
        sendError(connection, 400,
                  std::string("Nothing to ") + verb + ": provide non-empty blocks or messages",
                  "invalid_request_error", "invalid_request", context->requestId(),
                  request.keep_alive);
        logCompletion(context, rejected_prefix + "empty");
        clearActiveRequest(session);
        return;
    }

    // The callback fires on the scheduler's RPC loop. Hop back to the frontend
    // loop that owns the client connection, and re-validate that this
    // connection is still serving this request before writing to it -- a
    // keep-alive client may have moved on to its next request by then.
    const std::weak_ptr<nebula::net::TcpConnection> weak_connection = connection;
    const auto lifetime = lifetime_alive_;
    const std::size_t block_count = blocks.size();
    const auto done = [this, lifetime, weak_connection, context, backend_id, block_count,
                       keep_alive = request.keep_alive, label, verb](
                          nebula::base::Result<infergate::scheduler::PrefixBlocksResult> result) mutable {
        const auto locked = weak_connection.lock();
        if (!locked) {
            context->finishOnce(RequestState::kCancelled);
            return;
        }
        locked->loop()->queueInLoop(
            [this, lifetime, locked, context, backend_id, block_count, keep_alive, label, verb,
             result = std::move(result)]() mutable {
                if (!lifetime->load(std::memory_order_acquire)) return;
                ConnectionSession* active = findActiveSession(locked, context);
                if (active == nullptr || !locked->connected()) {
                    context->finishOnce(RequestState::kCancelled);
                    return;
                }
                (void)context->transitionTo(RequestState::kRunning);
                if (!result.ok()) {
                    const int status = result.status().code() ==
                                               nebula::base::StatusCode::kNotFound
                                           ? 404
                                           : 503;
                    context->finishOnce(RequestState::kFailed);
                    sendError(locked, status,
                              std::string("Prefix ") + verb + " failed: " +
                                  result.status().message(),
                              status == 404 ? "invalid_request_error" : "backend_error",
                              status == 404 ? "backend_not_found"
                                            : "scheduler_unavailable",
                              context->requestId(), keep_alive);
                    logCompletion(context,
                                  std::string(label) + "=true failed=true backend_id=" +
                                      backend_id);
                    clearActiveRequest(*active);
                    return;
                }
                infergate::http::HttpResponse response;
                response.status_code = 200;
                response.reason = infergate::http::reasonPhrase(200);
                response.keep_alive = keep_alive;
                response.headers["content-type"] = "application/json; charset=utf-8";
                response.headers["x-request-id"] = context->requestId();
                response.body = infergate::scheduler::encodePrefixBlocksResult(result.value());
                locked->send(infergate::http::serializeResponse(response));
                if (!keep_alive) {
                    locked->shutdown();
                }
                (void)context->markFirstTokenWritten();
                context->finishOnce(RequestState::kCompleted);
                logCompletion(context,
                              std::string(label) + "=true backend_id=" + backend_id +
                                  " blocks=" + std::to_string(block_count) +
                                  " forgotten=" + std::to_string(result.value().forgotten) +
                                  " remembered=" + std::to_string(result.value().remembered) +
                                  " remaining=" + std::to_string(result.value().remaining));
                clearActiveRequest(*active);
            });
    };
    if (is_forget) {
        scheduler_client_->forgetPrefixBlocks(backend_id, std::move(blocks), done);
    } else {
        scheduler_client_->rememberPrefixBlocks(backend_id, std::move(blocks), done);
    }
}

void ProxyServer::handlePrefixClear(
    const nebula::net::TcpConnectionPtr& connection,
    const std::shared_ptr<RequestContext>& context, std::string backend_id,
    bool keep_alive) {
    connection->loop()->assertInLoopThread();
    // Same lifetime/thread-hop discipline as handlePrefixMutation's callback:
    // the RPC completes on the scheduler client's loop, the connection lives
    // on this one, and a keep-alive client may have moved on by then.
    const std::weak_ptr<nebula::net::TcpConnection> weak_connection = connection;
    const auto lifetime = lifetime_alive_;
    const auto done = [this, lifetime, weak_connection, context, backend_id,
                       keep_alive](nebula::base::Result<
                                   infergate::scheduler::PrefixBlocksResult> result) mutable {
        const auto locked = weak_connection.lock();
        if (!locked) {
            context->finishOnce(RequestState::kCancelled);
            return;
        }
        locked->loop()->queueInLoop(
            [this, lifetime, locked, context, backend_id, keep_alive,
             result = std::move(result)]() mutable {
                if (!lifetime->load(std::memory_order_acquire)) return;
                ConnectionSession* active = findActiveSession(locked, context);
                if (active == nullptr || !locked->connected()) {
                    context->finishOnce(RequestState::kCancelled);
                    return;
                }
                (void)context->transitionTo(RequestState::kRunning);
                if (!result.ok()) {
                    const int status = result.status().code() ==
                                               nebula::base::StatusCode::kNotFound
                                           ? 404
                                           : 503;
                    context->finishOnce(RequestState::kFailed);
                    sendError(locked, status,
                              std::string("Prefix clear failed: ") +
                                  result.status().message(),
                              status == 404 ? "invalid_request_error" : "backend_error",
                              status == 404 ? "backend_not_found" : "scheduler_unavailable",
                              context->requestId(), keep_alive);
                    logCompletion(context,
                                  std::string("prefix_clear=true failed=true backend_id=") +
                                      backend_id);
                    clearActiveRequest(*active);
                    return;
                }
                infergate::http::HttpResponse response;
                response.status_code = 200;
                response.reason = infergate::http::reasonPhrase(200);
                response.keep_alive = keep_alive;
                response.headers["content-type"] = "application/json; charset=utf-8";
                response.headers["x-request-id"] = context->requestId();
                response.body = infergate::scheduler::encodePrefixBlocksResult(result.value());
                locked->send(infergate::http::serializeResponse(response));
                if (!keep_alive) {
                    locked->shutdown();
                }
                (void)context->markFirstTokenWritten();
                context->finishOnce(RequestState::kCompleted);
                // No blocks= field: clear is addressed by backend, and the
                // count that matters is how many resident blocks it dropped.
                logCompletion(context,
                              std::string("prefix_clear=true backend_id=") + backend_id +
                                  " forgotten=" + std::to_string(result.value().forgotten) +
                                  " remaining=" + std::to_string(result.value().remaining));
                clearActiveRequest(*active);
            });
    };
    scheduler_client_->clearPrefixBlocks(std::move(backend_id), done);
}

}  // namespace infergate::proxy
