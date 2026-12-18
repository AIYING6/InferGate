#include "infergate/scheduler/scheduler_client.h"

#include <algorithm>
#include <iostream>
#include <utility>
#include <vector>

#include "nebula/net/event_loop.h"
#include "nebula/net/event_loop_thread.h"
#include "nebula/net/inet_address.h"
#include "nebula/rpc/rpc_channel.h"

namespace infergate::scheduler {
namespace {

using nebula::base::Result;
using nebula::base::Status;
using nebula::base::StatusCode;

}  // namespace

std::shared_ptr<SchedulerClient> SchedulerClient::create(
    std::string host, std::uint16_t port,
    std::chrono::milliseconds rpc_timeout,
    std::chrono::milliseconds snapshot_max_age) {
    auto client = std::shared_ptr<SchedulerClient>(new SchedulerClient(
        std::move(host), port, rpc_timeout, snapshot_max_age));
    client->initialize();
    return client;
}

SchedulerClient::SchedulerClient(std::string host, std::uint16_t port,
                                 std::chrono::milliseconds rpc_timeout,
                                 std::chrono::milliseconds snapshot_max_age)
    : host_(std::move(host)),
      port_(port),
      rpc_timeout_(rpc_timeout),
      snapshot_max_age_(snapshot_max_age) {
    if (host_.empty() || port_ == 0U) {
        throw std::invalid_argument("Invalid scheduler address");
    }
    if (rpc_timeout_ <= std::chrono::milliseconds::zero() ||
        snapshot_max_age_ <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("Scheduler timeout and snapshot max age must be positive");
    }
}

void SchedulerClient::initialize() {
    loop_thread_ = std::make_unique<nebula::net::EventLoopThread>(
        nebula::net::EventLoopThread::ThreadInitCallback{},
        "infergate-scheduler-client");
    loop_ = loop_thread_->startLoop();
    channel_ = nebula::rpc::RpcChannel::create(
        loop_, nebula::net::InetAddress(host_, port_), "InferSchedulerChannel");
    channel_->setReconnectBackoff(std::chrono::milliseconds(50),
                                  std::chrono::seconds(1), 2.0);
}

SchedulerClient::~SchedulerClient() { stop(); }

void SchedulerClient::start() {
    bool expected = false;
    if (!started_.compare_exchange_strong(expected, true)) {
        return;
    }
    stopping_.store(false);
    channel_->connect();
    const std::weak_ptr<SchedulerClient> weak_self = weak_from_this();
    loop_->runAfter(std::chrono::milliseconds(50), [weak_self] {
        if (const auto self = weak_self.lock()) {
            self->refreshSnapshot();
        }
    });
    loop_->runEvery(std::chrono::milliseconds(500), [weak_self] {
        if (const auto self = weak_self.lock()) {
            self->refreshSnapshot();
        }
    });
    loop_->runEvery(std::chrono::milliseconds(25), [weak_self] {
        if (const auto self = weak_self.lock()) {
            self->renewDueLeases();
        }
    });
}

void SchedulerClient::stop() {
    if (!channel_ || !loop_) {
        return;
    }
    bool expected = false;
    if (!stopping_.compare_exchange_strong(expected, true)) {
        return;
    }
    channel_->disconnect();
    channel_.reset();
    loop_thread_.reset();
    loop_ = nullptr;
    started_.store(false);
}

void SchedulerClient::pickEndpoint(PickRequest request, PickCallback callback) {
    if (!callback) {
        return;
    }
    if (!channel_ || stopping_.load()) {
        std::cerr << "SchedulerClient PickEndpoint degraded to local snapshot: "
                  << (channel_ ? "client stopping" : "no channel")
                  << " request_id=" << request.request_id << '\n';
        callback(pickFromLocalSnapshot(request));
        return;
    }

    nebula::rpc::RpcCallOptions options;
    options.caller = "infergate-proxy";
    options.idempotent = false;
    const std::weak_ptr<SchedulerClient> weak_self = weak_from_this();
    // Encode BEFORE the call expression: the callback lambda move-captures
    // `request`, and argument evaluation order is unspecified, so an inline
    // encodePickRequest(request) could observe the moved-from object and send
    // an empty model/request_id to the scheduler.
    const std::string payload = encodePickRequest(request);
    (void)channel_->callAsync(
        "InferScheduler", "PickEndpoint", payload, rpc_timeout_,
        [weak_self, request = std::move(request), callback = std::move(callback)](
            Result<nebula::rpc::RpcResponse> rpc_result) mutable {
            const auto self = weak_self.lock();
            if (!self) {
                callback(Status(StatusCode::kUnavailable,
                                "SchedulerClient has been destroyed"));
                return;
            }
            if (rpc_result.ok()) {
                auto decoded = decodePickResult(rpc_result.value().payload);
                if (decoded.ok()) {
                    self->trackRemoteLease(decoded.value());
                    callback(std::move(decoded));
                    self->refreshSnapshot();
                    return;
                }
            }
            auto fallback = self->pickFromLocalSnapshot(request);
            if (!fallback.ok()) {
                std::string reason = rpc_result.ok()
                                         ? "Failed to decode scheduler response: " +
                                               decodePickResult(rpc_result.value().payload)
                                                   .status()
                                                   .message()
                                         : "Scheduler RPC failed: " +
                                               rpc_result.status().message();
                callback(Status(StatusCode::kUnavailable,
                                reason + "; local snapshot is also unavailable: " +
                                    fallback.status().message()));
                return;
            }
            // Silent degradation is an operator trap: a proxy that quietly
            // stops leasing from the scheduler hides capacity drift and
            // bypasses lease persistence entirely. Always say why.
            std::cerr << "SchedulerClient PickEndpoint degraded to local snapshot: "
                      << (rpc_result.ok()
                              ? "decode failed: " +
                                    decodePickResult(rpc_result.value().payload)
                                        .status()
                                        .message()
                              : "rpc failed: " + rpc_result.status().toString())
                      << " request_id=" << request.request_id << '\n';
            callback(std::move(fallback));
        },
        std::move(options));
}

void SchedulerClient::reportCompletion(
    const PickResult& pick, bool success,
    std::optional<std::uint64_t> ttft_ms, std::string error_type) {
    if (pick.local_fallback) {
        decrementLocalActive(pick.backend_id);
        return;
    }
    if (!channel_ || stopping_.load() || pick.lease_id.empty()) {
        return;
    }
    CompletionReport report;
    report.lease_id = pick.lease_id;
    report.success = success;
    report.ttft_ms = ttft_ms;
    report.error_type = std::move(error_type);
    // Keep the lease in remote_leases_ while completion is retried. The normal
    // heartbeat therefore prevents transient control-plane failures from
    // prematurely expiring capacity accounting. On terminal success/NotFound,
    // or after bounded retries are exhausted, the lease is forgotten.
    sendCompletion(std::move(report), 2U, std::chrono::milliseconds(50));
}

void SchedulerClient::sendCompletion(CompletionReport report,
                                     std::size_t retries_remaining,
                                     std::chrono::milliseconds retry_delay) {
    if (!channel_ || stopping_.load()) {
        forgetRemoteLease(report.lease_id);
        return;
    }
    nebula::rpc::RpcCallOptions options;
    options.caller = "infergate-proxy";
    options.idempotent = true;
    const std::weak_ptr<SchedulerClient> weak_self = weak_from_this();
    const std::string payload = encodeCompletionReport(report);
    (void)channel_->callAsync(
        "InferScheduler", "CompleteLease", payload, rpc_timeout_,
        [weak_self, report = std::move(report), retries_remaining, retry_delay](
            Result<nebula::rpc::RpcResponse> result) mutable {
            const auto self = weak_self.lock();
            if (!self) return;
            if (result.ok() || result.status().code() == StatusCode::kNotFound) {
                self->forgetRemoteLease(report.lease_id);
                return;
            }
            if (retries_remaining == 0U || self->stopping_.load() ||
                self->loop_ == nullptr) {
                std::cerr << "Failed to report lease completion after retries, lease_id="
                          << report.lease_id
                          << " error=" << result.status().toString() << '\n';
                self->forgetRemoteLease(report.lease_id);
                return;
            }
            const auto next_delay = std::min(retry_delay * 2,
                                             std::chrono::milliseconds(500));
            self->loop_->runAfter(retry_delay,
                [weak_self, report = std::move(report), retries_remaining, next_delay]() mutable {
                    if (const auto locked = weak_self.lock()) {
                        locked->sendCompletion(std::move(report),
                                               retries_remaining - 1U, next_delay);
                    }
                });
        },
        std::move(options));
}

void SchedulerClient::reportTelemetry(BackendTelemetryReport report) {
    if (!channel_ || stopping_.load() || report.backend_id.empty()) return;
    nebula::rpc::RpcCallOptions options;
    options.caller = "infergate-proxy";
    options.idempotent = true;
    (void)channel_->callAsync(
        "InferScheduler", "ReportTelemetry", encodeBackendTelemetryReport(report),
        rpc_timeout_, [](Result<nebula::rpc::RpcResponse>) {}, std::move(options));
}

void SchedulerClient::forgetPrefixBlocks(std::string backend_id,
                                         std::vector<std::uint64_t> blocks,
                                         PrefixBlocksCallback callback) {
    mutatePrefixBlocks("ForgetPrefixBlocks", std::move(backend_id), std::move(blocks),
                       std::move(callback));
}

void SchedulerClient::rememberPrefixBlocks(std::string backend_id,
                                           std::vector<std::uint64_t> blocks,
                                           PrefixBlocksCallback callback) {
    mutatePrefixBlocks("RememberPrefixBlocks", std::move(backend_id), std::move(blocks),
                       std::move(callback));
}

void SchedulerClient::clearPrefixBlocks(std::string backend_id,
                                        PrefixBlocksCallback callback) {
    // Same wire shape ({"backend_id", "blocks": []}) and same result decoder as
    // forget/remember; only the method name differs.
    mutatePrefixBlocks("ClearPrefixBlocks", std::move(backend_id), {},
                       std::move(callback));
}

void SchedulerClient::mutatePrefixBlocks(const char* method, std::string backend_id,
                                         std::vector<std::uint64_t> blocks,
                                         PrefixBlocksCallback callback) {
    if (!callback) {
        return;
    }
    if (!channel_ || stopping_.load()) {
        // No local fallback: the learned LRU lives in the scheduler process,
        // so a proxy-side mutation would be a no-op that reports success.
        callback(Status(StatusCode::kUnavailable,
                        channel_ ? "SchedulerClient is stopping"
                                 : "SchedulerClient has no channel"));
        return;
    }
    PrefixBlocksReport report;
    report.backend_id = std::move(backend_id);
    report.blocks = std::move(blocks);
    nebula::rpc::RpcCallOptions options;
    options.caller = "infergate-proxy";
    // Idempotent: forgetting an absent block is a no-op and remembering a
    // resident block only refreshes recency, so a retry after a transport
    // error cannot corrupt state.
    options.idempotent = true;
    const std::string payload = encodePrefixBlocksReport(report);
    (void)channel_->callAsync(
        "InferScheduler", method, payload, rpc_timeout_,
        [callback = std::move(callback)](
            Result<nebula::rpc::RpcResponse> rpc_result) mutable {
            if (!rpc_result.ok()) {
                callback(rpc_result.status());
                return;
            }
            callback(decodePrefixBlocksResult(rpc_result.value().payload));
        },
        std::move(options));
}

void SchedulerClient::trackRemoteLease(const PickResult& pick) {
    if (pick.local_fallback || pick.lease_id.empty() ||
        pick.lease_ttl <= std::chrono::milliseconds::zero()) return;
    const auto interval = std::max(std::chrono::milliseconds(25), pick.lease_ttl / 3);
    std::lock_guard lock(remote_lease_mutex_);
    remote_leases_[pick.lease_id] =
        RemoteLease{pick.lease_ttl, std::chrono::steady_clock::now() + interval};
}

void SchedulerClient::forgetRemoteLease(std::string_view lease_id) {
    std::lock_guard lock(remote_lease_mutex_);
    remote_leases_.erase(std::string(lease_id));
}

void SchedulerClient::renewDueLeases() {
    if (!channel_ || stopping_.load() || !channel_->connected()) return;
    std::vector<std::pair<std::string, std::chrono::milliseconds>> due;
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard lock(remote_lease_mutex_);
        for (auto& [lease_id, lease] : remote_leases_) {
            if (lease.next_renew <= now) {
                due.emplace_back(lease_id, lease.ttl);
                lease.next_renew = now +
                    std::max(std::chrono::milliseconds(25), lease.ttl / 3);
            }
        }
    }
    for (const auto& [lease_id, ttl] : due) {
        (void)ttl;
        nebula::rpc::RpcCallOptions options;
        options.caller = "infergate-proxy";
        options.idempotent = true;
        const std::weak_ptr<SchedulerClient> weak_self = weak_from_this();
        (void)channel_->callAsync(
            "InferScheduler", "RenewLease", lease_id, rpc_timeout_,
            [weak_self, lease_id](Result<nebula::rpc::RpcResponse> result) {
                if (result.ok()) return;
                if (result.status().code() == StatusCode::kNotFound) {
                    if (const auto self = weak_self.lock()) {
                        self->forgetRemoteLease(lease_id);
                    }
                }
            },
            std::move(options));
    }
}

std::shared_ptr<const BackendSnapshot> SchedulerClient::cachedSnapshot() const {
    std::lock_guard lock(snapshot_mutex_);
    return snapshot_;
}

void SchedulerClient::refreshSnapshot() {
    if (!channel_ || stopping_.load() || !channel_->connected()) {
        return;
    }
    nebula::rpc::RpcCallOptions options;
    options.caller = "infergate-proxy";
    options.idempotent = true;
    const std::weak_ptr<SchedulerClient> weak_self = weak_from_this();
    (void)channel_->callAsync(
        "InferScheduler", "GetSnapshot", "{}", rpc_timeout_,
        [weak_self](Result<nebula::rpc::RpcResponse> result) {
            const auto self = weak_self.lock();
            if (!self || !result.ok()) {
                return;
            }
            auto decoded = decodeBackendSnapshot(result.value().payload);
            if (!decoded.ok()) {
                return;
            }
            std::lock_guard lock(self->snapshot_mutex_);
            self->snapshot_ =
                std::make_shared<const BackendSnapshot>(std::move(decoded.value()));
            self->snapshot_refreshed_at_ = std::chrono::steady_clock::now();
        },
        std::move(options));
}

Result<PickResult> SchedulerClient::pickFromLocalSnapshot(
    const PickRequest& request) {
    std::lock_guard lock(snapshot_mutex_);
    if (!snapshot_) {
        return Status(StatusCode::kUnavailable, "Scheduler snapshot is not available yet");
    }
    if (std::chrono::steady_clock::now() - snapshot_refreshed_at_ >
        snapshot_max_age_) {
        return Status(StatusCode::kUnavailable, "Scheduler snapshot is stale");
    }

    const BackendInfo* selected = nullptr;
    double selected_score = 0.0;
    for (const auto& backend : snapshot_->backends) {
        const std::size_t local_active = local_active_[backend.backend_id];
        if (!backendEligibleForRequest(backend, request, local_active)) {
            continue;
        }
        const double candidate_score =
            backendSchedulingScore(backend, request, local_active);
        if (selected == nullptr || candidate_score < selected_score ||
            (candidate_score == selected_score &&
             backend.backend_id < selected->backend_id)) {
            selected = &backend;
            selected_score = candidate_score;
        }
    }
    if (selected == nullptr) {
        return Status(StatusCode::kUnavailable,
                      "Local snapshot has no available backend");
    }
    ++local_active_[selected->backend_id];

    PickResult result;
    result.backend_id = selected->backend_id;
    result.host = selected->host;
    result.port = selected->port;
    result.endpoint = selected->endpoint();
    result.lease_id = "local_" + request.request_id;
    result.lease_ttl = snapshot_max_age_;
    result.policy_version = snapshot_->version;
    result.degraded = selected->health == HealthState::kDegraded ||
                      selected->circuit == CircuitState::kHalfOpen;
    result.local_fallback = true;
    // The local fallback path only sees the immutable snapshot, which carries
    // the static cached_prefixes set but not the scheduler-side block LRU, so
    // it can only report the legacy binary hit. Learned affinity is a
    // scheduler-authoritative signal and degrades to 0/1 here.
    result.prefix_cache_affinity =
        !request.prefix_cache_key.empty() &&
        selected->hasCachedPrefix(request.prefix_cache_key);
    result.prefix_affinity = result.prefix_cache_affinity ? 1.0 : 0.0;
    if (selected->kv_cache_capacity_tokens > 0U) {
        const std::size_t requested = effectiveKvDemandTokens(*selected, request,
                                                              result.prefix_affinity);
        result.token_pressure = static_cast<double>(
            selected->kv_cache_used_tokens + requested) /
            static_cast<double>(selected->kv_cache_capacity_tokens);
    }
    return result;
}

void SchedulerClient::decrementLocalActive(std::string_view backend_id) {
    std::lock_guard lock(snapshot_mutex_);
    const auto iterator = local_active_.find(backend_id);
    if (iterator == local_active_.end()) {
        return;
    }
    if (iterator->second > 0U) {
        --iterator->second;
    }
}

}  // namespace infergate::scheduler
