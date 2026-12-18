#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>

#include "infergate/scheduler/prefix_cache_lru.h"
#include "test_support.h"

int main() {
    using infergate::scheduler::PrefixCacheLru;

    // ---- Disabled by default (capacity 0): remembers nothing -------------
    PrefixCacheLru disabled;
    INFERGATE_CHECK(disabled.capacity() == 0U);
    disabled.remember({1U, 2U, 3U});
    INFERGATE_CHECK(disabled.empty());
    INFERGATE_CHECK(disabled.affinity({1U, 2U, 3U}) == 0.0);

    // ---- Basic remember / affinity -------------------------------------
    PrefixCacheLru lru;
    lru.setCapacity(4U);
    INFERGATE_CHECK(lru.capacity() == 4U);
    lru.remember({10U, 20U, 30U});
    INFERGATE_CHECK(lru.size() == 3U);
    INFERGATE_CHECK(lru.affinity({10U, 20U, 30U}) == 1.0);
    INFERGATE_CHECK(lru.affinity({10U, 20U, 99U}) > 0.66 && lru.affinity({10U, 20U, 99U}) < 0.67);
    INFERGATE_CHECK(lru.affinity({10U, 99U, 30U}) > 0.33 && lru.affinity({10U, 99U, 30U}) < 0.34);
    INFERGATE_CHECK(lru.affinity({99U, 20U, 30U}) == 0.0);  // first miss stops scan
    INFERGATE_CHECK(lru.affinity({}) == 0.0);                // empty chain

    // ---- Longer chain, strictly more blocks held -> non-decreasing ------
    lru.remember({10U, 20U, 30U, 40U});
    const double three = lru.affinity({10U, 20U, 30U});
    const double four = lru.affinity({10U, 20U, 30U, 40U});
    INFERGATE_CHECK(three == 1.0);
    INFERGATE_CHECK(four == 1.0);
    INFERGATE_CHECK(lru.affinity({10U, 20U, 30U, 40U, 50U}) == 0.8);

    // ---- Eviction is LRU, oldest tail goes first ------------------------
    // Capacity 4 holds 10,20,30,40 in insertion order (affinity never touches
    // recency). Inserting 50 must evict 10, the oldest.
    lru.remember({50U});
    INFERGATE_CHECK(lru.size() == 4U);
    INFERGATE_CHECK(lru.affinity({10U}) == 0.0);  // evicted
    INFERGATE_CHECK(lru.affinity({20U}) == 1.0);
    INFERGATE_CHECK(lru.affinity({50U}) == 1.0);

    // ---- remember touches existing entries (refreshes recency) ----------
    PrefixCacheLru small;
    small.setCapacity(2U);
    small.remember({1U, 2U});
    small.remember({1U});  // refresh 1U -> 2U is now LRU
    small.remember({3U});  // evicts 2U
    INFERGATE_CHECK(small.affinity({1U}) == 1.0);
    INFERGATE_CHECK(small.affinity({2U}) == 0.0);
    INFERGATE_CHECK(small.affinity({3U}) == 1.0);

    // ---- forget removes a single block and says whether it was there ----
    INFERGATE_CHECK(small.forget(3U));    // resident -> true
    INFERGATE_CHECK(small.affinity({3U}) == 0.0);
    INFERGATE_CHECK(!small.forget(3U));   // already gone -> false, idempotent
    INFERGATE_CHECK(small.size() == 1U);

    // ---- rememberCounted reports only NEW insertions --------------------
    // Mirrors forget()'s bool: a block that was already resident only had its
    // recency refreshed, so it is not counted. Replaying an event is a no-op.
    PrefixCacheLru counted;
    counted.setCapacity(8U);
    INFERGATE_CHECK(counted.rememberCounted({1U, 2U, 3U}) == 3U);
    INFERGATE_CHECK(counted.rememberCounted({1U, 2U, 3U}) == 0U);  // all resident
    INFERGATE_CHECK(counted.rememberCounted({1U, 2U, 3U, 4U}) == 1U);  // 4 is new
    INFERGATE_CHECK(counted.rememberCounted({}) == 0U);            // empty chain
    INFERGATE_CHECK(counted.size() == 4U);
    INFERGATE_CHECK(counted.rememberCounted({2U}) == 0U);          // still resident
    // Recency refresh on replay: 1,2,3 inserted, 4 inserted, then 2 touched.
    // Capacity 3 evicts by LRU age; 1 is now the oldest, so it goes first.
    counted.setCapacity(3U);
    INFERGATE_CHECK(counted.affinity({1U}) == 0.0);
    INFERGATE_CHECK(counted.affinity({2U}) == 1.0);
    INFERGATE_CHECK(counted.affinity({3U}) == 1.0);
    INFERGATE_CHECK(counted.affinity({4U}) == 1.0);
    // Disabled LRU (capacity 0) remembers nothing and reports 0 inserted.
    counted.setCapacity(0U);
    INFERGATE_CHECK(counted.rememberCounted({9U}) == 0U);
    INFERGATE_CHECK(counted.empty());

    // ---- Shrinking capacity evicts overflow immediately ----------------
    small.setCapacity(1U);
    INFERGATE_CHECK(small.size() == 1U);
    small.remember({7U});
    INFERGATE_CHECK(small.size() == 1U);
    INFERGATE_CHECK(small.affinity({1U}) == 0.0);
    INFERGATE_CHECK(small.affinity({7U}) == 1.0);
    small.setCapacity(0U);
    INFERGATE_CHECK(small.empty());

    // ---- clear() empties everything and reports how many were resident ---
    // Mirrors forget()'s bool and rememberCounted()'s count: the caller must
    // be able to tell "we corrected a stale estimate" from "already empty".
    PrefixCacheLru cleared;
    cleared.setCapacity(8U);
    INFERGATE_CHECK(cleared.clear() == 0U);  // empty LRU -> 0, idempotent
    cleared.remember({1U, 2U, 3U, 4U});
    INFERGATE_CHECK(cleared.size() == 4U);
    INFERGATE_CHECK(cleared.clear() == 4U);  // all resident blocks dropped
    INFERGATE_CHECK(cleared.empty());
    INFERGATE_CHECK(cleared.capacity() == 8U);  // capacity is config, not state
    INFERGATE_CHECK(cleared.affinity({1U, 2U, 3U, 4U}) == 0.0);
    INFERGATE_CHECK(cleared.clear() == 0U);     // replay -> 0
    // Still usable afterwards: a BlockStored after AllBlocksCleared re-learns.
    INFERGATE_CHECK(cleared.rememberCounted({1U, 2U}) == 2U);
    INFERGATE_CHECK(cleared.affinity({1U, 2U}) == 1.0);
    // forget still works after a clear.
    INFERGATE_CHECK(cleared.forget(1U));
    INFERGATE_CHECK(cleared.size() == 1U);
    INFERGATE_CHECK(cleared.affinity({2U}) == 1.0);
    // Disabled LRU: nothing resident, clear reports 0.
    cleared.setCapacity(0U);
    INFERGATE_CHECK(cleared.clear() == 0U);

    std::cout << "prefix_cache_lru_test passed\n";
    return EXIT_SUCCESS;
}
