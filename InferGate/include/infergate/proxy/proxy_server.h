#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "infergate/base/blocking_task_executor.h"
#include "infergate/http/http_parser.h"
#include "infergate/openai/chat_completion.h"
#include "infergate/http/sse.h"
#include "infergate/proxy/request_context.h"
#include "infergate/scheduler/scheduler_types.h"
#include "infergate/security/idempotency_store.h"
#include "infergate/redis/distributed_state.h"
#include "infergate/redis/redis_client.h"
#include "infergate/security/jwt_hs256.h"
#include "infergate/telemetry/telemetry.h"
#include "nebula/base/noncopyable.h"
#include "nebula/base/result.h"
#include "nebula/base/status.h"
#include "nebula/net/callbacks.h"

namespace nebula::net {
class Buffer;
class EventLoop;
class TcpServer;
}

namespace infergate::backend {
class BackendRequestHandle;
class HttpBackendClient;
class BackendConnectionPool;
}

namespace infergate::scheduler {
class SchedulerClient;
}

namespace infergate::proxy {

struct ProxyOptions {
    std::size_t stream_high_water_mark{256U * 1024U};
    std::size_t stream_hard_limit{1024U * 1024U};
    bool use_scheduler{false};
    std::chrono::milliseconds backend_request_timeout{30000};
    std::chrono::milliseconds scheduler_rpc_timeout{500};
    std::chrono::milliseconds scheduler_snapshot_max_age{3000};
    bool require_auth{false};
    std::string jwt_hs256_secret;
    std::optional<std::string> jwt_issuer;
    std::optional<std::string> jwt_audience;
    bool enable_idempotency{true};
    std::size_t idempotency_max_entries{4096U};
    // Owner-lease window for an in-flight idempotent request. A crashed owner
    // blocks retries of the same key for this long before a takeover is allowed.
    std::chrono::seconds idempotency_running_ttl{120};
    // Replay-cache window for a completed response. Deliberately longer than
    // running_ttl: a client retrying after a network blip should hit the cache.
    std::chrono::seconds idempotency_ttl{600};
    bool use_redis_distributed_state{false};
    std::string redis_host{"127.0.0.1"};
    std::uint16_t redis_port{6379};
    std::string redis_password;
    int redis_database{0};
    std::string redis_key_prefix{"infergate"};
    std::size_t distributed_rate_limit_rps{0U};
    std::size_t redis_connection_pool_size{4U};
    std::size_t redis_worker_threads{4U};
    std::size_t redis_task_queue_capacity{1024U};
    std::size_t backend_connections_per_endpoint{4U};
    std::size_t backend_io_threads{2U};
    std::size_t backend_pool_cache_capacity{64U};
    std::size_t frontend_io_threads{2U};
    bool console_access_log{false};
    std::string telemetry_jsonl_path;
    std::size_t telemetry_queue_capacity{1024U};
};

/**
 * OpenAI-compatible HTTP proxy with buffered and SSE streaming responses.
 *
 * The proxy owns request cancellation, TTFT/runtime metrics, slow-client
 * backpressure, and either direct backend routing or Scheduler-issued
 * endpoint leases. The Scheduler remains outside the token data path.
 */
class ProxyServer final : private nebula::base::NonCopyable {
  public:
    ProxyServer(nebula::net::EventLoop* loop, std::uint16_t listen_port,
                std::string backend_host, std::uint16_t backend_port,
                ProxyOptions options = {});
    ~ProxyServer();

    void start();

    // Graceful shutdown (sgl-router `--shutdown-drain-secs` semantics).
    //
    // beginDrain() flips the proxy into draining mode: /readyz starts answering
    // 503 so orchestrators stop sending new traffic, and any *new* chat request
    // is rejected with 503 "draining" instead of being dispatched. In-flight
    // requests keep running to completion. Call activeRequestCount() from the
    // owner's drain timer and quit the EventLoop once it reaches zero or the
    // drain deadline expires. Must be called in the loop thread.
    void beginDrain();
    [[nodiscard]] bool draining() const noexcept { return draining_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t activeRequestCount() const noexcept {
        return active_requests_.load(std::memory_order_acquire);
    }

  private:
    struct ConnectionSession {
        infergate::http::HttpRequestParser parser;
        bool busy{false};
        bool response_started{false};
        bool done_seen{false};
        bool request_keep_alive{true};
        std::shared_ptr<RequestContext> active_context;
        std::shared_ptr<infergate::backend::BackendRequestHandle> backend_request;
        std::unique_ptr<infergate::http::SseParser> sse_parser;
        std::optional<infergate::scheduler::PickResult> scheduler_pick;
        std::optional<infergate::security::AuthPrincipal> principal;
        std::string idempotency_key;
        std::string idempotency_fingerprint;
        std::string idempotency_attempt_id;
        // Buffered requests that carry an Idempotency-Key keep a copy of the
        // body so a single 5xx from the backend can be replayed once on the
        // same pool. Non-idempotent requests leave this empty and never retry:
        // a replay could bill the client twice for a side effect we cannot
        // observe. Set when the retry has been spent so a second 5xx passes
        // straight through to the client.
        std::string retry_body;
        bool retry_consumed{false};
    };

    void onConnection(const nebula::net::TcpConnectionPtr& connection);
    void onMessage(const nebula::net::TcpConnectionPtr& connection,
                   nebula::net::Buffer* buffer);
    void handleRequest(const nebula::net::TcpConnectionPtr& connection,
                       infergate::http::HttpRequest request);
    void scheduleRequest(const nebula::net::TcpConnectionPtr& connection,
                         infergate::http::HttpRequest request,
                         const std::shared_ptr<RequestContext>& context,
                         std::string model, bool streaming,
                         std::size_t estimated_input_tokens,
                         std::size_t max_output_tokens, bool requires_tools,
                         std::string prefix_cache_key,
                         std::vector<std::uint64_t> prefix_blocks);
    void runDistributedPreflight(
        const nebula::net::TcpConnectionPtr& connection,
        infergate::http::HttpRequest request,
        const std::shared_ptr<RequestContext>& context,
        infergate::openai::ChatCompletionRequest chat_request,
        std::string idempotency_key, std::string idempotency_fingerprint,
        std::string rate_limit_subject);
    void continueAfterDistributedPreflight(
        const nebula::net::TcpConnectionPtr& connection,
        infergate::http::HttpRequest request,
        const std::shared_ptr<RequestContext>& context,
        infergate::openai::ChatCompletionRequest chat_request,
        std::string idempotency_key, std::string idempotency_fingerprint,
        nebula::base::Status status, std::string error_stage,
        bool rate_allowed,
        std::optional<infergate::security::IdempotencyDecision> decision);
    bool applyIdempotencyDecision(
        const nebula::net::TcpConnectionPtr& connection,
        const std::shared_ptr<RequestContext>& context,
        const infergate::http::HttpRequest& request,
        const infergate::security::IdempotencyDecision& decision,
        std::string idempotency_key, std::string idempotency_fingerprint);
    void dispatchValidatedRequest(
        const nebula::net::TcpConnectionPtr& connection,
        infergate::http::HttpRequest request,
        const std::shared_ptr<RequestContext>& context,
        const infergate::openai::ChatCompletionRequest& chat_request);
    void onEndpointSelected(
        const nebula::net::TcpConnectionPtr& connection,
        infergate::http::HttpRequest request,
        const std::shared_ptr<RequestContext>& context, bool streaming,
        nebula::base::Result<infergate::scheduler::PickResult> result);
    void handleBufferedRequest(
        const nebula::net::TcpConnectionPtr& connection,
        infergate::http::HttpRequest request,
        const std::shared_ptr<RequestContext>& context,
        const std::shared_ptr<infergate::backend::BackendConnectionPool>& backend_client);
    // Re-posts the buffered body once on the same backend pool after a 5xx.
    // Only called when ConnectionSession::retry_body is non-empty, i.e. the
    // client supplied an Idempotency-Key and a replay is explicitly safe.
    void retryBufferedRequestOnce(
        const nebula::net::TcpConnectionPtr& connection,
        const std::shared_ptr<RequestContext>& context, bool request_keep_alive);
    void handleStreamingRequest(
        const nebula::net::TcpConnectionPtr& connection,
        infergate::http::HttpRequest request,
        const std::shared_ptr<RequestContext>& context,
        const std::shared_ptr<infergate::backend::BackendConnectionPool>& backend_client);

    void finishBackendRequest(const nebula::net::TcpConnectionPtr& connection,
                              const std::shared_ptr<RequestContext>& context,
                              bool request_keep_alive,
                              nebula::base::Result<infergate::http::HttpResponse> result);
    void onBackendStreamHeaders(const nebula::net::TcpConnectionPtr& connection,
                                const std::shared_ptr<RequestContext>& context,
                                infergate::http::HttpResponse response);
    void onBackendStreamBody(const nebula::net::TcpConnectionPtr& connection,
                             const std::shared_ptr<RequestContext>& context,
                             std::string body);
    void onBackendStreamComplete(const nebula::net::TcpConnectionPtr& connection,
                                 const std::shared_ptr<RequestContext>& context,
                                 nebula::base::Status status);

    void sendStreamingHead(const nebula::net::TcpConnectionPtr& connection,
                           const std::shared_ptr<RequestContext>& context,
                           bool keep_alive);
    bool sendSseEvent(const nebula::net::TcpConnectionPtr& connection,
                      ConnectionSession& session,
                      const infergate::http::SseEvent& event);
    void failStreamingRequest(const nebula::net::TcpConnectionPtr& connection,
                              ConnectionSession& session,
                              const std::shared_ptr<RequestContext>& context,
                              std::string message, std::string code);
    void handleSlowClient(const nebula::net::TcpConnectionPtr& connection,
                          std::size_t buffered_bytes);
    // POST /admin/prefix/forget and /admin/prefix/remember -- precise-mode
    // correction of the scheduler's learned prefix LRU in either direction.
    // Body: {"backend_id", "blocks": [16-hex, ...]} or {"backend_id",
    // "messages": [{role, content}, ...]}; messages are hashed with the same
    // chain the routing path uses.
    // POST /admin/prefix/clear -- precise-mode reset (vLLM AllBlocksCleared).
    // Body: {"backend_id"} only; blocks or messages in the body are rejected
    // rather than ignored, because a stray body turning "correct two blocks"
    // into "drop the whole backend's cache knowledge" must never be silent.
    // Scheduler mode only: in direct mode there is no learned LRU to correct,
    // so all three endpoints answer 404.
    enum class PrefixMutation { kForget, kRemember, kClear };
    void handlePrefixMutation(PrefixMutation kind,
                              const nebula::net::TcpConnectionPtr& connection,
                              infergate::http::HttpRequest request,
                              const std::shared_ptr<RequestContext>& context,
                              ConnectionSession& session);
    // Body already validated (backend_id only); owns the RPC round trip and
    // the response for /admin/prefix/clear. Session is re-resolved from the
    // connection in the callback, so it is not passed in.
    void handlePrefixClear(const nebula::net::TcpConnectionPtr& connection,
                           const std::shared_ptr<RequestContext>& context,
                           std::string backend_id, bool keep_alive);
    void cancelSessionRequest(ConnectionSession& session, RequestState state,
                              std::string_view reason);
    void reportSchedulerCompletion(ConnectionSession& session,
                                   const std::shared_ptr<RequestContext>& context,
                                   bool success, std::string error_type);
    std::shared_ptr<infergate::backend::BackendConnectionPool> getOrCreateBackendClient(
        const infergate::scheduler::PickResult& pick);
    void clearActiveRequest(ConnectionSession& session);
    [[nodiscard]] std::shared_ptr<ConnectionSession> sessionFor(
        const nebula::net::TcpConnectionPtr& connection) const;
    ConnectionSession* findActiveSession(
        const nebula::net::TcpConnectionPtr& connection,
        const std::shared_ptr<RequestContext>& context);

    void sendJson(const nebula::net::TcpConnectionPtr& connection, int status_code,
                  std::string body, bool keep_alive, std::string request_id);
    void sendError(const nebula::net::TcpConnectionPtr& connection, int status_code,
                   std::string message, std::string type, std::string code,
                   std::string request_id, bool keep_alive);
    void logCompletion(const std::shared_ptr<RequestContext>& context,
                       std::string_view extra = {});
    [[nodiscard]] std::string prometheusMetrics() const;
    std::string nextRequestId();

    nebula::net::EventLoop* loop_;
    // Asynchronous callbacks capture this token before capturing `this`. The
    // token outlives TcpServer connection callbacks and prevents queued work
    // from dereferencing a ProxyServer whose destructor has started.
    std::shared_ptr<std::atomic_bool> lifetime_alive_{
        std::make_shared<std::atomic_bool>(true)};
    std::unique_ptr<nebula::net::TcpServer> server_;
    std::shared_ptr<infergate::backend::BackendConnectionPool> direct_backend_client_;
    std::shared_ptr<infergate::scheduler::SchedulerClient> scheduler_client_;
    struct BackendClientCacheEntry {
        std::shared_ptr<infergate::backend::BackendConnectionPool> client;
        std::uint64_t last_used{0U};
    };
    std::map<std::string, BackendClientCacheEntry, std::less<>> backend_clients_;
    mutable std::mutex backend_clients_mutex_;
    std::uint64_t backend_client_use_clock_{0U};
    ProxyOptions options_;
    std::unique_ptr<infergate::security::JwtHs256Verifier> auth_verifier_;
    infergate::security::IdempotencyStore idempotency_store_;
    std::shared_ptr<infergate::redis::RedisClientPool> redis_pool_;
    std::unique_ptr<infergate::base::BlockingTaskExecutor> redis_blocking_executor_;
    std::unique_ptr<infergate::redis::RedisIdempotencyStore> redis_idempotency_store_;
    std::unique_ptr<infergate::redis::RedisFixedWindowRateLimiter> redis_rate_limiter_;
    std::shared_ptr<infergate::telemetry::TelemetrySink> telemetry_sink_;
    std::unique_ptr<infergate::telemetry::AsyncTelemetryPipeline> telemetry_pipeline_;
    std::atomic_uint64_t next_request_id_{1};
    std::atomic_bool draining_{false};
    std::atomic_uint64_t requests_total_{0};
    std::atomic_uint64_t active_requests_{0};
    std::atomic_uint64_t completed_requests_{0};
    std::atomic_uint64_t rejected_requests_{0};
    std::atomic_uint64_t failed_requests_{0};
    std::atomic_uint64_t cancelled_requests_{0};
    std::atomic_uint64_t timed_out_requests_{0};
    std::atomic_uint64_t ttft_observations_{0};
    std::atomic_uint64_t ttft_milliseconds_sum_{0};
    // Prometheus histogram buckets are cumulative: <=25, <=50, <=100,
    // <=250, <=500, <=1000 ms, and +Inf.
    std::array<std::atomic_uint64_t, 7> ttft_milliseconds_buckets_{};
    // Scheduler-reported prefix-cache affinity of the chosen backend, one
    // observation per request that reached a scheduling decision. Buckets are
    // cumulative: <=0.25, <=0.5, <=0.75, <=1, and +Inf.
    std::atomic_uint64_t prefix_affinity_observations_{0};
    std::atomic_uint64_t prefix_affinity_sum_millis_{0};
    std::array<std::atomic_uint64_t, 5> prefix_affinity_buckets_{};
    // hit = affinity > 0 (same threshold the scheduler uses for its
    // prefix_cache_affinity flag); full = affinity == 1 (prompt entirely
    // cached, no prefill work left for the backend).
    std::atomic_uint64_t prefix_cache_hits_total_{0};
    std::atomic_uint64_t prefix_cache_full_hits_total_{0};
};

}  // namespace infergate::proxy
