#pragma once

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>

namespace infergate::proxy {

enum class RequestState {
    kAccepted,
    kQueued,
    kDispatching,
    kRunning,
    kStreaming,
    kCompleted,
    kCancelled,
    kTimedOut,
    kRejected,
    kFailed,
};

std::string_view requestStateName(RequestState state) noexcept;
bool isTerminalState(RequestState state) noexcept;

class RequestContext final {
  public:
    explicit RequestContext(std::string request_id);

    [[nodiscard]] const std::string& requestId() const noexcept { return request_id_; }
    [[nodiscard]] RequestState state() const;
    [[nodiscard]] std::chrono::steady_clock::time_point arrivalTime() const noexcept {
        return arrival_time_;
    }

    bool transitionTo(RequestState next_state);
    bool finishOnce(RequestState terminal_state);
    bool markFirstTokenWritten();
    void recordOutputEvent();
    void setSchedulingAssignment(std::string backend_id, std::string lease_id,
                                 bool degraded, double prefix_affinity = 0.0);
    [[nodiscard]] std::string backendId() const;
    [[nodiscard]] std::string leaseId() const;
    [[nodiscard]] bool degradedScheduling() const;
    // Estimated fraction of the prompt's prefix blocks the assigned backend
    // already held at pick time (scheduler-side block LRU). 0 when unknown.
    [[nodiscard]] double prefixAffinity() const;
    [[nodiscard]] std::optional<std::chrono::milliseconds> gatewayTtft() const;
    [[nodiscard]] std::size_t outputEventCount() const;

  private:
    static bool validTransition(RequestState from, RequestState to) noexcept;

    std::string request_id_;
    std::chrono::steady_clock::time_point arrival_time_;
    mutable std::mutex mutex_;
    RequestState state_{RequestState::kAccepted};
    std::optional<std::chrono::steady_clock::time_point> first_token_written_time_;
    std::size_t output_event_count_{0U};
    std::string backend_id_;
    std::string lease_id_;
    bool degraded_scheduling_{false};
    double prefix_affinity_{0.0};
};

}  // namespace infergate::proxy
