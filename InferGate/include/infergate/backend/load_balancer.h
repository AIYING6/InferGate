#pragma once

#include <cstddef>
#include <span>

namespace infergate::backend::detail {

/**
 * Selects the least-loaded connection, scanning from start_index so ties are
 * distributed round-robin rather than permanently favoring connection zero.
 */
[[nodiscard]] inline std::size_t selectLeastLoadedIndex(
    std::span<const std::size_t> loads, std::size_t start_index) {
    if (loads.empty()) {
        return 0U;
    }

    const std::size_t start = start_index % loads.size();
    std::size_t best = start;
    std::size_t best_load = loads[best];
    for (std::size_t offset = 1U; offset < loads.size(); ++offset) {
        const std::size_t index = (start + offset) % loads.size();
        if (loads[index] < best_load) {
            best = index;
            best_load = loads[index];
            if (best_load == 0U) {
                break;
            }
        }
    }
    return best;
}

}  // namespace infergate::backend::detail
