#pragma once

#include <chrono>
#include <cstddef>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace infergate::security {

struct CachedHttpResponse {
    int status_code{200};
    std::string body;
};

enum class IdempotencyDecisionKind { kStarted, kReplay, kInProgress, kConflict, kOverloaded };

struct IdempotencyDecision {
    IdempotencyDecisionKind kind{IdempotencyDecisionKind::kStarted};
    std::optional<CachedHttpResponse> response;
    std::string attempt_id;
};

class IdempotencyStore final {
  public:
    // running_ttl: how long a RUNNING record is kept as the owner's lease. If
    //   the owner dies without abort(), a retry can take over after this window.
    //   Should be comfortably longer than the longest legitimate request.
    // done_ttl: how long a completed response is cached for replay. Usually
    //   much longer than running_ttl so clients that retry after a network
    //   blip still get the cached answer instead of re-billing the backend.
    // Splitting the two fixes the previous single-TTL compromise: a long TTL
    // kept dead owners stuck for too long, a short one evicted replay caches
    // too early.
    explicit IdempotencyStore(std::size_t max_entries = 4096U,
                              std::chrono::seconds running_ttl = std::chrono::seconds(120),
                              std::chrono::seconds done_ttl = std::chrono::minutes(10));

    IdempotencyDecision begin(std::string key, std::string fingerprint);
    void complete(std::string_view key, std::string_view fingerprint,
                  std::string_view attempt_id, CachedHttpResponse response);
    void abort(std::string_view key, std::string_view fingerprint,
               std::string_view attempt_id);
    std::size_t reapExpired();
    [[nodiscard]] std::size_t size() const;

    static std::string sha256Hex(std::string_view data);

  private:
    enum class State { kRunning, kDone };
    struct Entry {
        std::string fingerprint;
        State state{State::kRunning};
        std::optional<CachedHttpResponse> response;
        std::chrono::steady_clock::time_point expires_at;
        std::uint64_t generation{0U};
        std::string attempt_id;
    };

    void reapExpiredLocked(std::chrono::steady_clock::time_point now);
    [[nodiscard]] bool evictDoneLocked();

    const std::size_t max_entries_;
    const std::chrono::seconds running_ttl_;
    const std::chrono::seconds done_ttl_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Entry> entries_;
    std::uint64_t generation_{0U};
};

}  // namespace infergate::security
