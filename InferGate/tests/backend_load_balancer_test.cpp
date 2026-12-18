#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <random>
#include <span>
#include <thread>
#include <vector>

#include "infergate/backend/load_balancer.h"

namespace {

std::size_t referenceSelect(std::span<const std::size_t> loads, std::size_t start) {
    if (loads.empty()) return 0U;
    start %= loads.size();
    std::size_t best = start;
    for (std::size_t offset = 1; offset < loads.size(); ++offset) {
        const std::size_t index = (start + offset) % loads.size();
        if (loads[index] < loads[best]) best = index;
    }
    return best;
}

bool deterministicCases() {
    using infergate::backend::detail::selectLeastLoadedIndex;
    const std::vector<std::size_t> a{7, 3, 9, 4};
    if (selectLeastLoadedIndex(a, 0) != 1U) return false;

    const std::vector<std::size_t> ties{5, 5, 5, 5};
    for (std::size_t start = 0; start < ties.size(); ++start) {
        if (selectLeastLoadedIndex(ties, start) != start) return false;
    }

    const std::vector<std::size_t> zero{4, 2, 0, 9};
    if (selectLeastLoadedIndex(zero, 0) != 2U) return false;
    return true;
}

bool randomizedReferenceModel() {
    using infergate::backend::detail::selectLeastLoadedIndex;
    std::mt19937_64 random(0xC0FFEEU);
    std::uniform_int_distribution<std::size_t> size_dist(1U, 32U);
    std::uniform_int_distribution<std::size_t> load_dist(0U, 1000U);
    for (std::size_t round = 0; round < 5000U; ++round) {
        std::vector<std::size_t> loads(size_dist(random));
        for (auto& load : loads) load = load_dist(random);
        const std::size_t start = random();
        if (selectLeastLoadedIndex(loads, start) != referenceSelect(loads, start)) return false;
    }
    return true;
}

bool concurrentPureSelection() {
    using infergate::backend::detail::selectLeastLoadedIndex;
    const std::vector<std::size_t> loads{8, 6, 3, 7, 9, 3, 4, 8};
    std::atomic_bool ok{true};
    std::vector<std::thread> threads;
    for (std::size_t t = 0; t < 8U; ++t) {
        threads.emplace_back([&, t] {
            for (std::size_t i = 0; i < 10000U; ++i) {
                const std::size_t start = i + t;
                if (selectLeastLoadedIndex(loads, start) != referenceSelect(loads, start)) {
                    ok.store(false, std::memory_order_relaxed);
                    return;
                }
            }
        });
    }
    for (auto& thread : threads) thread.join();
    return ok.load(std::memory_order_relaxed);
}

}  // namespace

int main() {
    if (!deterministicCases() || !randomizedReferenceModel() || !concurrentPureSelection()) {
        std::cerr << "backend least-loaded selection test failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "BACKEND_LOAD_BALANCER_OK\n";
    return EXIT_SUCCESS;
}
