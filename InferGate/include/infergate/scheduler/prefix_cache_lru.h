#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <unordered_map>
#include <vector>

namespace infergate::scheduler {

/**
 * 文件作用：
 *   Router-side approximation of one backend's KV prefix cache.
 *
 *   The scheduler never sees the engine's real block table. What it can do
 *   is remember which prompt prefixes it recently routed to a backend and
 *   assume the engine kept them (vLLM/SGLang automatic prefix caching does
 *   exactly that until memory pressure evicts). Capacity is sized from the
 *   backend's KV budget so this LRU evicts at roughly the same point the
 *   engine would.
 *
 *   This is the "estimated mode" of prefix-cache-aware routing (same split
 *   as llm-d / Alibaba ACK: estimated = router-side approximation, precise =
 *   subscribe to engine KV events). A precise-mode event feed can populate
 *   the same LRU later without touching the scoring code.
 */
class PrefixCacheLru {
  public:
    PrefixCacheLru() = default;

    // capacity_blocks == 0 disables caching: nothing is ever remembered and
    // affinity is always 0. Used when a backend declares no KV budget.
    void setCapacity(std::size_t capacity_blocks) noexcept;

    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] std::size_t size() const noexcept { return index_.size(); }
    [[nodiscard]] bool empty() const noexcept { return index_.empty(); }

    // Remember that the backend now holds this prefix. Inserts every block
    // in order; evicts least-recently-used entries when over capacity.
    void remember(const std::vector<std::uint64_t>& blocks);
    // Same as remember(), but reports how many blocks were newly inserted.
    // A block that was already resident only has its recency refreshed and is
    // not counted, so `inserted == 0` means the estimate was already right.
    // Idempotent: replaying the same event twice cannot inflate the count.
    [[nodiscard]] std::size_t rememberCounted(const std::vector<std::uint64_t>& blocks);

    // Forgets a single block. A precise-mode BlockRemoved event maps here.
    // Returns true if the block was resident (and is now gone); false if it
    // was already absent, so a caller can tell "we corrected the estimate"
    // from "the estimate was already right". Idempotent either way.
    bool forget(std::uint64_t block);

    // Removes every block. Maps a precise-mode AllBlocksCleared event (vLLM
    // emits it on cache reset and on sleep level 1, which drops all KV
    // blocks). Returns how many were resident, so a caller can tell "we
    // corrected a stale estimate" from "the LRU was already empty". Idempotent:
    // the second clear returns 0.
    [[nodiscard]] std::size_t clear();

    // Fraction of `blocks` this backend holds as a *contiguous prefix*.
    // Scanning stops at the first miss: a cached block that is not reachable
    // from the start of the prompt cannot be reused by the engine, so
    // counting it would overstate affinity. Returns 0 for an empty input.
    [[nodiscard]] double affinity(const std::vector<std::uint64_t>& blocks) const;

  private:
    void touch(std::unordered_map<std::uint64_t, std::list<std::uint64_t>::iterator>::iterator it);
    void evictOverflow();

    std::size_t capacity_{0U};
    std::list<std::uint64_t> order_;  // front = most recently used
    std::unordered_map<std::uint64_t, std::list<std::uint64_t>::iterator> index_;
};

}  // namespace infergate::scheduler
