#include "infergate/scheduler/scheduler_server.h"

#include <chrono>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "infergate/scheduler/scheduler_types.h"
#include "nebula/net/event_loop.h"
#include "nebula/net/inet_address.h"
#include "nebula/rpc/rpc_server.h"

namespace infergate::scheduler {

SchedulerServer::SchedulerServer(nebula::net::EventLoop* loop,
                                 std::uint16_t listen_port,
                                 std::shared_ptr<SchedulerCore> core)
    : loop_(loop), core_(std::move(core)) {
    if (loop_ == nullptr) {
        throw std::invalid_argument("Scheduler EventLoop must not be null");
    }
    if (!core_) {
        throw std::invalid_argument("SchedulerCore must not be null");
    }
    rpc_server_ = std::make_unique<nebula::rpc::RpcServer>(
        loop_, nebula::net::InetAddress(listen_port), "InferSchedulerRpcServer");
    rpc_server_->setThreadCount(1);
    rpc_server_->setWorkerThreadCount(2U);
    rpc_server_->setWorkerQueueCapacity(256U);

    auto status = rpc_server_->registerMethod(
        "InferScheduler", "PickEndpoint",
        [core = core_](std::string_view payload,
                       const nebula::rpc::RpcRequestContext&)
            -> nebula::base::Result<std::string> {
            auto request = decodePickRequest(payload);
            if (!request.ok()) {
                return request.status();
            }
            auto result = core->pickEndpoint(request.value());
            if (!result.ok()) {
                return result.status();
            }
            return encodePickResult(result.value());
        });
    if (!status.ok()) {
        throw std::runtime_error(status.toString());
    }

    status = rpc_server_->registerMethod(
        "InferScheduler", "CompleteLease",
        [core = core_](std::string_view payload,
                       const nebula::rpc::RpcRequestContext&)
            -> nebula::base::Result<std::string> {
            auto report = decodeCompletionReport(payload);
            if (!report.ok()) {
                return report.status();
            }
            auto complete_status = core->completeLease(report.value());
            if (!complete_status.ok()) {
                return complete_status;
            }
            return std::string(R"({"released":true})");
        });
    if (!status.ok()) {
        throw std::runtime_error(status.toString());
    }

    status = rpc_server_->registerMethod(
        "InferScheduler", "RenewLease",
        [core = core_](std::string_view payload,
                       const nebula::rpc::RpcRequestContext&)
            -> nebula::base::Result<std::string> {
            auto renew_status = core->renewLease(payload);
            if (!renew_status.ok()) return renew_status;
            return std::string(R"({"renewed":true})");
        });
    if (!status.ok()) throw std::runtime_error(status.toString());

    status = rpc_server_->registerMethod(
        "InferScheduler", "ReportTelemetry",
        [core = core_](std::string_view payload,
                       const nebula::rpc::RpcRequestContext&)
            -> nebula::base::Result<std::string> {
            auto report = decodeBackendTelemetryReport(payload);
            if (!report.ok()) return report.status();
            auto report_status = core->reportTelemetry(report.value());
            if (!report_status.ok()) return report_status;
            return std::string(R"({"updated":true})");
        });
    if (!status.ok()) throw std::runtime_error(status.toString());

    // Precise-mode correction. Unlike ReportTelemetry these answer with
    // what they did, because the caller (operator / feed adapter) needs to
    // know whether the estimate was actually wrong.
    status = rpc_server_->registerMethod(
        "InferScheduler", "ForgetPrefixBlocks",
        [core = core_](std::string_view payload,
                       const nebula::rpc::RpcRequestContext&)
            -> nebula::base::Result<std::string> {
            auto report = decodePrefixBlocksReport(payload);
            if (!report.ok()) return report.status();
            auto result = core->forgetPrefixBlocks(report.value().backend_id,
                                                   report.value().blocks);
            if (!result.ok()) return result.status();
            return encodePrefixBlocksResult(result.value());
        });
    if (!status.ok()) throw std::runtime_error(status.toString());

    status = rpc_server_->registerMethod(
        "InferScheduler", "RememberPrefixBlocks",
        [core = core_](std::string_view payload,
                       const nebula::rpc::RpcRequestContext&)
            -> nebula::base::Result<std::string> {
            auto report = decodePrefixBlocksReport(payload);
            if (!report.ok()) return report.status();
            auto result = core->rememberPrefixBlocks(report.value().backend_id,
                                                     report.value().blocks);
            if (!result.ok()) return result.status();
            return encodePrefixBlocksResult(result.value());
        });
    if (!status.ok()) throw std::runtime_error(status.toString());

    // Precise-mode reset (vLLM AllBlocksCleared). Same result shape as the
    // two above; the request carries only backend_id, and the empty block
    // list is meaningful here (it is not accepted for forget/remember).
    status = rpc_server_->registerMethod(
        "InferScheduler", "ClearPrefixBlocks",
        [core = core_](std::string_view payload,
                       const nebula::rpc::RpcRequestContext&)
            -> nebula::base::Result<std::string> {
            auto report = decodePrefixBlocksReport(payload);
            if (!report.ok()) return report.status();
            auto result = core->clearPrefixBlocks(report.value().backend_id);
            if (!result.ok()) return result.status();
            return encodePrefixBlocksResult(result.value());
        });
    if (!status.ok()) throw std::runtime_error(status.toString());

    status = rpc_server_->registerMethod(
        "InferScheduler", "GetSnapshot",
        [core = core_](std::string_view,
                       const nebula::rpc::RpcRequestContext&)
            -> nebula::base::Result<std::string> {
            return encodeBackendSnapshot(*core->snapshot());
        });
    if (!status.ok()) {
        throw std::runtime_error(status.toString());
    }
}

SchedulerServer::~SchedulerServer() {
    if (lease_reaper_timer_.valid()) {
        loop_->cancel(lease_reaper_timer_);
    }
}

void SchedulerServer::start() {
    if (started_) {
        return;
    }
    started_ = true;
    const std::weak_ptr<SchedulerCore> weak_core = core_;
    lease_reaper_timer_ =
        loop_->runEvery(std::chrono::milliseconds(100), [weak_core] {
            if (const auto core = weak_core.lock()) {
                (void)core->reapExpiredLeases();
            }
        });
    rpc_server_->start();
}

void SchedulerServer::stopAccepting() {
    if (rpc_server_) {
        rpc_server_->stopAccepting();
    }
}

std::size_t SchedulerServer::activeCallCount() const {
    return rpc_server_ ? rpc_server_->activeCallCount() : 0U;
}

}  // namespace infergate::scheduler
