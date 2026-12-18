#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "infergate/kv_events/msgpack.h"
#include "nebula/base/result.h"
#include "nebula/base/status.h"

namespace infergate::kv_events {

/**
 * 文件作用：
 *   Typed view of vLLM's KVEventBatch (vllm.distributed.kv_events).
 *
 *   Schema facts this code relies on, all verified empirically against
 *   msgspec rather than assumed from docs:
 *
 *   - The top-level EventBatch is `array_like=True`: [ts, events, dp_rank?].
 *     data_parallel_rank has a default and omit_defaults=True, so the array
 *     is 2 or 3 elements depending on whether DP is on.
 *   - Each event is a *map*, not an array: KVCacheEvent does not set
 *     array_like, so msgspec emits {"type": "BlockStored", ...fields}. The
 *     "type" key carries the tag because KVCacheEvent sets tag=True.
 *   - omit_defaults=True drops fields equal to their default, so every field
 *     except the tag must be treated as optional on decode.
 *   - block_hashes are bin (sha256, 32 bytes) by default, or uint64 when
 *     VLLM_KV_EVENTS_USE_INT_BLOCK_HASHES=1. Both are accepted.
 */

// One block hash as vLLM publishes it. Default is a 32-byte sha256; the
// legacy env flag makes it a uint64. Kept as raw bytes so nothing is lost.
struct BlockHash {
    std::string raw;  // 32 bytes (sha256) or 8 bytes big-endian (int mode)
};

enum class KvEventKind { kBlockStored, kBlockRemoved, kAllBlocksCleared };

struct KvEvent {
    KvEventKind kind{KvEventKind::kAllBlocksCleared};

    // BlockStored + BlockRemoved. For BlockStored the list is the blocks this
    // event stored, in prompt order; block_hashes[i] is the hash of the
    // i-th block *including* everything before it (vLLM hashes
    // (parent_hash, token_ids) so a block hash names a prefix).
    std::vector<BlockHash> block_hashes;

    // BlockStored only.
    std::vector<std::int64_t> token_ids;
    std::size_t block_size{0U};

    // BlockStored only. "GPU", "CPU", "FS" or "OBJ". Only "GPU" blocks live
    // in the engine's prefix cache; offloaded tiers are not what the router
    // is estimating, so the adapter ignores non-GPU store events.
    std::string medium;
};

struct KvEventBatch {
    double ts{0.0};
    std::vector<KvEvent> events;
    std::int64_t data_parallel_rank{0};
};

// Parses one msgpack payload (the third frame of vLLM's ZMQ multipart
// message: [topic, seq, payload]). Returns kInvalidArgument with a precise
// reason on any schema violation; unknown event tags are skipped with a
// warning rather than failing the batch, so a newer vLLM adding an event
// type does not break an older adapter.
[[nodiscard]] nebula::base::Result<KvEventBatch> decodeKvEventBatch(std::string_view payload);

// Parses the payload after it has already been through decodeMsgpack. Exposed
// so tests can feed hand-built Value trees without hand-rolling msgpack bytes.
[[nodiscard]] nebula::base::Result<KvEventBatch> decodeKvEventBatchFromValue(const Value& root);

}  // namespace infergate::kv_events
