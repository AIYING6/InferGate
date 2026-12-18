#include <cstdlib>
#include <string>
#include <thread>
#include <chrono>

#include "infergate/security/idempotency_store.h"
#include "test_support.h"

int main() {
    using namespace infergate::security;
    IdempotencyStore store(4U, std::chrono::seconds(60), std::chrono::seconds(60));
    const std::string fp = IdempotencyStore::sha256Hex("request-A");
    const std::string other = IdempotencyStore::sha256Hex("request-B");

    auto first = store.begin("idem-1", fp);
    INFERGATE_CHECK(first.kind == IdempotencyDecisionKind::kStarted);
    auto concurrent = store.begin("idem-1", fp);
    INFERGATE_CHECK(concurrent.kind == IdempotencyDecisionKind::kInProgress);
    auto conflict = store.begin("idem-1", other);
    INFERGATE_CHECK(conflict.kind == IdempotencyDecisionKind::kConflict);

    store.complete("idem-1", fp, first.attempt_id, CachedHttpResponse{200, R"({"ok":true})"});
    auto replay = store.begin("idem-1", fp);
    INFERGATE_CHECK(replay.kind == IdempotencyDecisionKind::kReplay);
    INFERGATE_CHECK(replay.response.has_value());
    INFERGATE_CHECK(replay.response->status_code == 200);
    INFERGATE_CHECK(replay.response->body == R"({"ok":true})");

    auto second = store.begin("idem-2", other);
    INFERGATE_CHECK(second.kind == IdempotencyDecisionKind::kStarted);
    store.abort("idem-2", other, second.attempt_id);
    INFERGATE_CHECK(store.begin("idem-2", other).kind == IdempotencyDecisionKind::kStarted);
    INFERGATE_CHECK(IdempotencyStore::sha256Hex("abc").size() == 64U);
    // A stale owner must not be able to complete or abort a newer attempt.
    IdempotencyStore fencing_store(1U, std::chrono::seconds(1), std::chrono::seconds(60));
    auto stale = fencing_store.begin("same", fp);
    INFERGATE_CHECK(stale.kind == IdempotencyDecisionKind::kStarted);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    auto fresh = fencing_store.begin("same", fp);
    INFERGATE_CHECK(fresh.kind == IdempotencyDecisionKind::kStarted);
    INFERGATE_CHECK(fresh.attempt_id != stale.attempt_id);
    fencing_store.complete("same", fp, stale.attempt_id,
                           CachedHttpResponse{200, "stale"});
    INFERGATE_CHECK(fencing_store.begin("same", fp).kind ==
                    IdempotencyDecisionKind::kInProgress);
    fencing_store.abort("same", fp, stale.attempt_id);
    INFERGATE_CHECK(fencing_store.begin("same", fp).kind ==
                    IdempotencyDecisionKind::kInProgress);
    fencing_store.complete("same", fp, fresh.attempt_id,
                           CachedHttpResponse{200, "fresh"});
    auto fenced_replay = fencing_store.begin("same", fp);
    INFERGATE_CHECK(fenced_replay.kind == IdempotencyDecisionKind::kReplay);
    INFERGATE_CHECK(fenced_replay.response->body == "fresh");

    // Capacity pressure must never evict an in-flight owner.
    IdempotencyStore bounded(1U, std::chrono::seconds(60), std::chrono::seconds(60));
    auto active = bounded.begin("active", fp);
    INFERGATE_CHECK(active.kind == IdempotencyDecisionKind::kStarted);
    INFERGATE_CHECK(bounded.begin("other", other).kind ==
                    IdempotencyDecisionKind::kOverloaded);
    INFERGATE_CHECK(bounded.begin("active", fp).kind ==
                    IdempotencyDecisionKind::kInProgress);
    // Retrying an in-flight key must not refresh the RUNNING owner lease.
    IdempotencyStore owner_lease_store(2U, std::chrono::seconds(1), std::chrono::seconds(60));
    auto dead_owner = owner_lease_store.begin("dead-owner", fp);
    INFERGATE_CHECK(dead_owner.kind == IdempotencyDecisionKind::kStarted);
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    INFERGATE_CHECK(owner_lease_store.begin("dead-owner", fp).kind ==
                    IdempotencyDecisionKind::kInProgress);
    std::this_thread::sleep_for(std::chrono::milliseconds(450));
    auto replacement_owner = owner_lease_store.begin("dead-owner", fp);
    INFERGATE_CHECK(replacement_owner.kind == IdempotencyDecisionKind::kStarted);
    INFERGATE_CHECK(replacement_owner.attempt_id != dead_owner.attempt_id);

    // Split TTLs: a RUNNING owner lease expires quickly so a crashed owner does
    // not block retries for long, while a DONE replay cache outlives it by design.
    IdempotencyStore split_store(4U, std::chrono::seconds(1), std::chrono::seconds(4));
    auto split_started = split_store.begin("split", fp);
    INFERGATE_CHECK(split_started.kind == IdempotencyDecisionKind::kStarted);
    split_store.complete("split", fp, split_started.attempt_id,
                         CachedHttpResponse{200, "cached"});
    INFERGATE_CHECK(split_store.begin("split", fp).kind ==
                    IdempotencyDecisionKind::kReplay);
    // After 1.2s the *running* window would have lapsed, but the DONE entry is
    // governed by done_ttl (4s) and must still replay.
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    auto still_cached = split_store.begin("split", fp);
    INFERGATE_CHECK(still_cached.kind == IdempotencyDecisionKind::kReplay);
    INFERGATE_CHECK(still_cached.response->body == "cached");
    // A RUNNING record, by contrast, must be reclaimable after running_ttl.
    IdempotencyStore short_owner(4U, std::chrono::seconds(1), std::chrono::seconds(60));
    auto stuck = short_owner.begin("stuck", fp);
    INFERGATE_CHECK(stuck.kind == IdempotencyDecisionKind::kStarted);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    INFERGATE_CHECK(short_owner.begin("stuck", fp).kind ==
                    IdempotencyDecisionKind::kStarted);

    // Non-2xx responses are cached with their real status so a replayed 4xx
    // stays a 4xx instead of being rewritten to 200.
    IdempotencyStore status_store(4U, std::chrono::seconds(60), std::chrono::seconds(60));
    auto rejected = status_store.begin("rejected", fp);
    status_store.complete("rejected", fp, rejected.attempt_id,
                          CachedHttpResponse{429, "{\"error\":\"busy\"}"});
    auto rejected_replay = status_store.begin("rejected", fp);
    INFERGATE_CHECK(rejected_replay.kind == IdempotencyDecisionKind::kReplay);
    INFERGATE_CHECK(rejected_replay.response->status_code == 429);

    return EXIT_SUCCESS;
}
