#include "infergate/kv_events/prefix_translator.h"

#include <cstring>

namespace infergate::kv_events {

std::uint64_t compressBlockHash(const BlockHash& hash) {
    // Works for both encodings: sha256 -> first 8 bytes; int mode -> the
    // exact 8 bytes that were published.
    std::uint64_t value = 0U;
    const std::size_t width = hash.raw.size() < 8U ? hash.raw.size() : 8U;
    for (std::size_t i = 0U; i < width; ++i) {
        value = (value << 8U) | static_cast<std::uint8_t>(hash.raw[i]);
    }
    return value;
}

std::vector<PrefixMutation> translateBatch(const KvEventBatch& batch, std::string backend_id,
                                           TranslateStats& stats) {
    ++stats.batches;
    std::vector<PrefixMutation> out;
    // Coalesce consecutive same-direction events into one report so a batch
    // that stores 200 blocks becomes one RPC, not 200.
    std::vector<std::uint64_t> pending_remember;
    std::vector<std::uint64_t> pending_forget;

    const auto flush_remember = [&]() {
        if (pending_remember.empty()) return;
        PrefixMutation mutation;
        mutation.kind = PrefixMutationKind::kRemember;
        mutation.report.backend_id = backend_id;
        mutation.report.blocks = std::move(pending_remember);
        pending_remember.clear();
        out.push_back(std::move(mutation));
    };
    const auto flush_forget = [&]() {
        if (pending_forget.empty()) return;
        PrefixMutation mutation;
        mutation.kind = PrefixMutationKind::kForget;
        mutation.report.backend_id = backend_id;
        mutation.report.blocks = std::move(pending_forget);
        pending_forget.clear();
        out.push_back(std::move(mutation));
    };

    for (const auto& event : batch.events) {
        ++stats.events_seen;
        switch (event.kind) {
            case KvEventKind::kBlockStored: {
                // Only GPU-resident blocks are in the engine's prefix cache.
                // CPU/FS/OBJ are offload tiers; counting them would make the
                // router believe a prefill can be skipped when it cannot.
                if (!event.medium.empty() && event.medium != "GPU") {
                    ++stats.skipped_offloaded;
                    continue;
                }
                flush_forget();
                for (const auto& hash : event.block_hashes) {
                    pending_remember.push_back(compressBlockHash(hash));
                }
                ++stats.events_applied;
                break;
            }
            case KvEventKind::kBlockRemoved: {
                flush_remember();
                for (const auto& hash : event.block_hashes) {
                    pending_forget.push_back(compressBlockHash(hash));
                }
                ++stats.events_applied;
                break;
            }
            case KvEventKind::kAllBlocksCleared: {
                // Anything still pending describes blocks the engine has
                // already dropped by now, so it must land BEFORE the clear
                // to keep the scheduler's final state equal to the engine's.
                flush_remember();
                flush_forget();
                PrefixMutation mutation;
                mutation.kind = PrefixMutationKind::kClear;
                mutation.report.backend_id = backend_id;
                out.push_back(std::move(mutation));
                ++stats.events_applied;
                break;
            }
        }
    }
    flush_remember();
    flush_forget();
    return out;
}

}  // namespace infergate::kv_events
