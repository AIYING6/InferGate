#include "infergate/proxy/request_context.h"

#include <stdexcept>

namespace infergate::proxy {

std::string_view requestStateName(RequestState state) noexcept {
    switch (state) {
        case RequestState::kAccepted: return "ACCEPTED";
        case RequestState::kQueued: return "QUEUED";
        case RequestState::kDispatching: return "DISPATCHING";
        case RequestState::kRunning: return "RUNNING";
        case RequestState::kStreaming: return "STREAMING";
        case RequestState::kCompleted: return "COMPLETED";
        case RequestState::kCancelled: return "CANCELLED";
        case RequestState::kTimedOut: return "TIMED_OUT";
        case RequestState::kRejected: return "REJECTED";
        case RequestState::kFailed: return "FAILED";
    }
    return "UNKNOWN";
}

bool isTerminalState(RequestState state) noexcept {
    return state == RequestState::kCompleted || state == RequestState::kCancelled ||
           state == RequestState::kTimedOut || state == RequestState::kRejected ||
           state == RequestState::kFailed;
}

RequestContext::RequestContext(std::string request_id)
    : request_id_(std::move(request_id)), arrival_time_(std::chrono::steady_clock::now()) {
    if (request_id_.empty()) {
        throw std::invalid_argument("Request ID must not be empty");
    }
}

RequestState RequestContext::state() const {
    std::lock_guard lock(mutex_);
    return state_;
}

bool RequestContext::transitionTo(RequestState next_state) {
    std::lock_guard lock(mutex_);
    if (isTerminalState(state_) || !validTransition(state_, next_state)) {
        return false;
    }
    state_ = next_state;
    return true;
}

bool RequestContext::finishOnce(RequestState terminal_state) {
    if (!isTerminalState(terminal_state)) {
        throw std::invalid_argument("finishOnce requires a terminal state");
    }
    std::lock_guard lock(mutex_);
    if (isTerminalState(state_)) {
        return false;
    }
    state_ = terminal_state;
    return true;
}


bool RequestContext::markFirstTokenWritten() {
    std::lock_guard lock(mutex_);
    if (isTerminalState(state_) || first_token_written_time_.has_value()) {
        return false;
    }
    first_token_written_time_ = std::chrono::steady_clock::now();
    return true;
}

void RequestContext::recordOutputEvent() {
    std::lock_guard lock(mutex_);
    if (!isTerminalState(state_)) {
        ++output_event_count_;
    }
}


void RequestContext::setSchedulingAssignment(std::string backend_id,
                                             std::string lease_id,
                                             bool degraded,
                                             double prefix_affinity) {
    std::lock_guard lock(mutex_);
    backend_id_ = std::move(backend_id);
    lease_id_ = std::move(lease_id);
    degraded_scheduling_ = degraded;
    prefix_affinity_ = prefix_affinity < 0.0 ? 0.0
                        : (prefix_affinity > 1.0 ? 1.0 : prefix_affinity);
}

std::string RequestContext::backendId() const {
    std::lock_guard lock(mutex_);
    return backend_id_;
}

std::string RequestContext::leaseId() const {
    std::lock_guard lock(mutex_);
    return lease_id_;
}

bool RequestContext::degradedScheduling() const {
    std::lock_guard lock(mutex_);
    return degraded_scheduling_;
}

double RequestContext::prefixAffinity() const {
    std::lock_guard lock(mutex_);
    return prefix_affinity_;
}

std::optional<std::chrono::milliseconds> RequestContext::gatewayTtft() const {
    std::lock_guard lock(mutex_);
    if (!first_token_written_time_.has_value()) {
        return std::nullopt;
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        *first_token_written_time_ - arrival_time_);
}

std::size_t RequestContext::outputEventCount() const {
    std::lock_guard lock(mutex_);
    return output_event_count_;
}

bool RequestContext::validTransition(RequestState from, RequestState to) noexcept {
    if (isTerminalState(to)) {
        return true;
    }
    switch (from) {
        case RequestState::kAccepted:
            return to == RequestState::kQueued || to == RequestState::kDispatching;
        case RequestState::kQueued:
            return to == RequestState::kDispatching;
        case RequestState::kDispatching:
            return to == RequestState::kRunning;
        case RequestState::kRunning:
            return to == RequestState::kStreaming;
        case RequestState::kStreaming:
            return false;
        case RequestState::kCompleted:
        case RequestState::kCancelled:
        case RequestState::kTimedOut:
        case RequestState::kRejected:
        case RequestState::kFailed:
            return false;
    }
    return false;
}

}  // namespace infergate::proxy
