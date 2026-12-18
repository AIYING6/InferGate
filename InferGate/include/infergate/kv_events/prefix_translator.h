#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "infergate/kv_events/vllm_events.h"
#include "infergate/scheduler/scheduler_types.h"

namespace infergate::kv_events {

/**
 * 文件作用：
 *   Translates decoded vLLM KV events into the scheduler's existing
 *   PrefixBlocksReport wire type, i.e. into forget / remember calls.
 *
 *   The hash-domain contract (read this before wiring the adapter to a
 *   real engine):
 *
 *   vLLM block hashes are sha256 over (parent_hash, token_ids, extra_keys).
 *   InferGate's estimated mode computes its own FNV-1a chain over 64-byte
 *   text blocks. The two never produce the same number, so the adapter
 *   *compresses* each vLLM hash to the uint64 the LRU stores
 *   (compressBlockHash: the first 8 bytes of the sha256, big-endian). For
 *   that to be meaningful the routing side must fill PickRequest::
 *   prefix_blocks with the SAME compression of the SAME engine hashes --
 *   i.e. precise mode requires an upstream that knows the engine's hashes.
 *   The adapter does not try to bridge text to tokens; that would need a
 *   tokenizer, which InferGate deliberately does not ship.
 *
 *   In other words: this file makes the *event* side exact. The *request*
 *   side becomes exact only when whoever sets prefix_blocks uses the engine's
 *   hashes. Until then, events flow and are counted, but they address LRU
 *   entries the estimated-mode router never created.
 */

// Deterministic 64-bit id for a vLLM block hash. The first 8 bytes of a
// sha256 are already uniformly distributed, so truncating loses nothing a
// 64-bit LRU key could keep. In int mode the raw is exactly those 8 bytes.
[[nodiscard]] std::uint64_t compressBlockHash(const BlockHash& hash);

// What the adapter is going to ask the scheduler to do. One batch of vLLM
// events maps to zero or more of these, in order, so BlockStored followed
// by BlockRemoved for the same block is applied as remember then forget.
enum class PrefixMutationKind {
    kRemember,  // RememberPrefixBlocks: the engine now holds these blocks
    kForget,    // ForgetPrefixBlocks: the engine dropped these blocks
    kClear,     // ClearPrefixBlocks: the engine dropped ALL of them
};
struct PrefixMutation {
    PrefixMutationKind kind{PrefixMutationKind::kRemember};
    // Only backend_id is meaningful for kClear: the clear is addressed by
    // backend and the scheduler enumerates its own LRU.
    infergate::scheduler::PrefixBlocksReport report;
};

struct TranslateStats {
    std::size_t batches{0U};
    std::size_t events_seen{0U};
    std::size_t events_applied{0U};
    std::size_t skipped_offloaded{0U};   // BlockStored with medium != GPU
    std::size_t skipped_unknown{0U};     // event type the decoder did not recognise
    std::size_t skipped_unattributed{0U};  // event with no backend mapping
};

// Translates one decoded batch. `backend_id` is the engine these events came
// from: one adapter instance subscribes to one engine, so the mapping is a
// configuration fact, not something recoverable from the payload (vLLM does
// not put a server identity in the event).
//
// AllBlocksCleared becomes a single kClear mutation. The scheduler empties
// the backend's LRU itself, in one step, so the adapter never needs a
// snapshot of what the LRU holds -- and there is no window between "read the
// LRU" and "forget what we read" for a concurrent BlockStored to slip into.
[[nodiscard]] std::vector<PrefixMutation> translateBatch(const KvEventBatch& batch,
                                                         std::string backend_id,
                                                         TranslateStats& stats);

}  // namespace infergate::kv_events
