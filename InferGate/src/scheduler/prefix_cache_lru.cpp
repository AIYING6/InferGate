#include "infergate/scheduler/prefix_cache_lru.h"

#include <algorithm>

namespace infergate::scheduler {

void PrefixCacheLru::setCapacity(std::size_t capacity_blocks) noexcept {
    capacity_ = capacity_blocks;
    evictOverflow();
}

void PrefixCacheLru::remember(const std::vector<std::uint64_t>& blocks) {
    (void)rememberCounted(blocks);
}

std::size_t PrefixCacheLru::rememberCounted(const std::vector<std::uint64_t>& blocks) {
    if (capacity_ == 0U || blocks.empty()) {
        return 0U;
    }
    std::size_t inserted = 0U;
    for (const std::uint64_t block : blocks) {
        const auto [it, was_inserted] = index_.emplace(block, std::list<std::uint64_t>::iterator{});
        if (!was_inserted) {
            touch(it);
            continue;
        }
        ++inserted;
        order_.push_front(block);
        it->second = order_.begin();
        evictOverflow();
    }
    return inserted;
}

bool PrefixCacheLru::forget(std::uint64_t block) {
    const auto it = index_.find(block);
    if (it == index_.end()) {
        return false;
    }
    order_.erase(it->second);
    index_.erase(it);
    return true;
}

std::size_t PrefixCacheLru::clear() {
    const std::size_t resident = index_.size();
    order_.clear();
    index_.clear();
    return resident;
}

double PrefixCacheLru::affinity(const std::vector<std::uint64_t>& blocks) const {
    if (blocks.empty() || index_.empty()) {
        return 0.0;
    }
    std::size_t matched = 0U;
    for (const std::uint64_t block : blocks) {
        if (index_.find(block) == index_.end()) {
            break;
        }
        ++matched;
    }
    return static_cast<double>(matched) / static_cast<double>(blocks.size());
}

void PrefixCacheLru::touch(
    std::unordered_map<std::uint64_t, std::list<std::uint64_t>::iterator>::iterator it) {
    order_.splice(order_.begin(), order_, it->second);
}

void PrefixCacheLru::evictOverflow() {
    while (index_.size() > capacity_) {
        const std::uint64_t victim = order_.back();
        order_.pop_back();
        index_.erase(victim);
    }
}

}  // namespace infergate::scheduler
