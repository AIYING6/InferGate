#include "infergate/security/idempotency_store.h"

#include <array>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>

#include <openssl/sha.h>

namespace infergate::security {

IdempotencyStore::IdempotencyStore(std::size_t max_entries,
                                   std::chrono::seconds running_ttl,
                                   std::chrono::seconds done_ttl)
    : max_entries_(max_entries), running_ttl_(running_ttl), done_ttl_(done_ttl) {
    if (max_entries_ == 0U || running_ttl_ <= std::chrono::seconds::zero() ||
        done_ttl_ <= std::chrono::seconds::zero()) {
        throw std::invalid_argument("IdempotencyStore capacity and TTLs must be positive");
    }
}

IdempotencyDecision IdempotencyStore::begin(std::string key, std::string fingerprint) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    reapExpiredLocked(now);
    if (const auto it = entries_.find(key); it != entries_.end()) {
        if (it->second.fingerprint != fingerprint) {
            return {IdempotencyDecisionKind::kConflict, std::nullopt, {}};
        }
        if (it->second.state == State::kRunning) {
            // RUNNING TTL is an owner lease. Observers retrying begin() must not
            // extend a dead owner's lifetime indefinitely.
            return {IdempotencyDecisionKind::kInProgress, std::nullopt, {}};
        }
        // DONE entries are cache records rather than ownership leases; replaying
        // may refresh their retention window.
        it->second.expires_at = now + done_ttl_;
        return {IdempotencyDecisionKind::kReplay, it->second.response, {}};
    }
    if (entries_.size() >= max_entries_ && !evictDoneLocked()) {
        return {IdempotencyDecisionKind::kOverloaded, std::nullopt, {}};
    }
    Entry entry;
    entry.fingerprint = std::move(fingerprint);
    entry.expires_at = now + running_ttl_;
    entry.generation = ++generation_;
    entry.attempt_id = std::to_string(entry.generation);
    const std::string attempt_id = entry.attempt_id;
    entries_.emplace(std::move(key), std::move(entry));
    return {IdempotencyDecisionKind::kStarted, std::nullopt, attempt_id};
}

void IdempotencyStore::complete(std::string_view key, std::string_view fingerprint,
                                std::string_view attempt_id, CachedHttpResponse response) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(std::string(key));
    if (it == entries_.end() || it->second.fingerprint != fingerprint ||
        it->second.attempt_id != attempt_id || it->second.state != State::kRunning) return;
    it->second.state = State::kDone;
    it->second.response = std::move(response);
    it->second.expires_at = now + done_ttl_;
    it->second.generation = ++generation_;
}

void IdempotencyStore::abort(std::string_view key, std::string_view fingerprint,
                             std::string_view attempt_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(std::string(key));
    if (it != entries_.end() && it->second.fingerprint == fingerprint &&
        it->second.attempt_id == attempt_id && it->second.state == State::kRunning) {
        entries_.erase(it);
    }
}

std::size_t IdempotencyStore::reapExpired() {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t before = entries_.size();
    reapExpiredLocked(std::chrono::steady_clock::now());
    return before - entries_.size();
}

std::size_t IdempotencyStore::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

std::string IdempotencyStore::sha256Hex(std::string_view data) {
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), digest.data());
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (const unsigned char byte : digest) out << std::setw(2) << static_cast<unsigned int>(byte);
    return out.str();
}

void IdempotencyStore::reapExpiredLocked(std::chrono::steady_clock::time_point now) {
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->second.expires_at <= now) it = entries_.erase(it);
        else ++it;
    }
}

bool IdempotencyStore::evictDoneLocked() {
    auto victim = entries_.end();
    std::uint64_t oldest = std::numeric_limits<std::uint64_t>::max();
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->second.state == State::kDone && it->second.generation < oldest) {
            oldest = it->second.generation;
            victim = it;
        }
    }
    if (victim == entries_.end()) return false;
    entries_.erase(victim);
    return true;
}

}  // namespace infergate::security
