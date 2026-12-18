#include "infergate/kv_events/vllm_events.h"

#include <utility>

namespace infergate::kv_events {

namespace {

using nebula::base::Result;
using nebula::base::Status;
using nebula::base::StatusCode;

Status invalid(std::string message) {
    return Status(StatusCode::kInvalidArgument, std::move(message));
}

Result<BlockHash> decodeBlockHash(const Value& value) {
    if (const auto* binary = std::get_if<Binary>(&value.inner())) {
        if (binary->data.size() != 32U) {
            return invalid("block_hashes: expected 32-byte sha256 bin, got " +
                           std::to_string(binary->data.size()) + " bytes");
        }
        return BlockHash{binary->data};
    }
    if (const auto* integer = std::get_if<std::int64_t>(&value.inner())) {
        // VLLM_KV_EVENTS_USE_INT_BLOCK_HASHES=1: a uint64 big-endian. Keep
        // the exact bit pattern; the sign of the int64 wrapper is irrelevant.
        std::string raw(8U, '\0');
        const auto bits = static_cast<std::uint64_t>(*integer);
        for (std::size_t i = 0U; i < 8U; ++i) {
            raw[7U - i] = static_cast<char>((bits >> (8U * i)) & 0xffU);
        }
        return BlockHash{std::move(raw)};
    }
    return invalid("block_hashes: expected bin (sha256) or int (uint64)");
}

Result<std::vector<BlockHash>> decodeBlockHashList(const Value& value) {
    auto array = asArray(value);
    if (!array.ok()) return invalid("block_hashes must be an array");
    std::vector<BlockHash> hashes;
    hashes.reserve(array.value()->items.size());
    for (const auto& item : array.value()->items) {
        auto hash = decodeBlockHash(item);
        if (!hash.ok()) return hash.status();
        hashes.push_back(std::move(hash.value()));
    }
    return hashes;
}

Result<std::vector<std::int64_t>> decodeTokenIds(const Value& value) {
    auto array = asArray(value);
    if (!array.ok()) return invalid("token_ids must be an array");
    std::vector<std::int64_t> ids;
    ids.reserve(array.value()->items.size());
    for (const auto& item : array.value()->items) {
        auto id = asInt(item);
        if (!id.ok()) return invalid("token_ids entries must be ints");
        ids.push_back(id.value());
    }
    return ids;
}

std::string decodeMedium(const Value& value) {
    if (auto text = asString(value); text.ok()) return std::string(text.value());
    return {};  // nil or absent -> unspecified
}

// Reads one event map. An unrecognised "type" returns kNotFound so the
// caller can skip it instead of failing the whole batch.
Result<KvEvent> decodeEvent(const Value& value) {
    auto map = asMap(value);
    if (!map.ok()) return invalid("event must be a map");
    const auto& fields = map.value()->entries;

    const auto type_it = fields.find("type");
    if (type_it == fields.end()) return invalid("event is missing the \"type\" tag");
    auto tag = asString(type_it->second);
    if (!tag.ok()) return invalid("event \"type\" must be a string");

    KvEvent event;
    if (tag.value() == "BlockStored") {
        event.kind = KvEventKind::kBlockStored;
    } else if (tag.value() == "BlockRemoved") {
        event.kind = KvEventKind::kBlockRemoved;
    } else if (tag.value() == "AllBlocksCleared") {
        event.kind = KvEventKind::kAllBlocksCleared;
        return event;  // no fields
    } else {
        return Status(StatusCode::kNotFound, "unknown event type: " + std::string(tag.value()));
    }

    const auto hashes_it = fields.find("block_hashes");
    if (hashes_it == fields.end()) return invalid(std::string(tag.value()) + " is missing block_hashes");
    auto hashes = decodeBlockHashList(hashes_it->second);
    if (!hashes.ok()) return hashes.status();
    event.block_hashes = std::move(hashes.value());

    if (const auto it = fields.find("medium"); it != fields.end()) {
        event.medium = decodeMedium(it->second);
    }

    if (event.kind == KvEventKind::kBlockStored) {
        const auto tokens_it = fields.find("token_ids");
        if (tokens_it == fields.end()) return invalid("BlockStored is missing token_ids");
        auto tokens = decodeTokenIds(tokens_it->second);
        if (!tokens.ok()) return tokens.status();
        event.token_ids = std::move(tokens.value());

        const auto size_it = fields.find("block_size");
        if (size_it == fields.end()) return invalid("BlockStored is missing block_size");
        auto size = asInt(size_it->second);
        if (!size.ok() || size.value() <= 0) return invalid("block_size must be a positive int");
        event.block_size = static_cast<std::size_t>(size.value());
    }
    return event;
}

}  // namespace

Result<KvEventBatch> decodeKvEventBatch(std::string_view payload) {
    auto root = decodeMsgpack(payload);
    if (!root.ok()) return root.status();
    return decodeKvEventBatchFromValue(root.value());
}

Result<KvEventBatch> decodeKvEventBatchFromValue(const Value& root) {
    auto array = asArray(root);
    if (!array.ok()) return invalid("KVEventBatch must be an array (EventBatch is array_like)");
    const auto& top = array.value()->items;
    if (top.size() != 2U && top.size() != 3U) {
        return invalid("KVEventBatch must have 2 or 3 elements, got " + std::to_string(top.size()));
    }
    KvEventBatch batch;
    auto ts = asDouble(top[0]);
    if (!ts.ok()) return invalid("KVEventBatch.ts must be a number");
    batch.ts = ts.value();

    auto events = asArray(top[1]);
    if (!events.ok()) return invalid("KVEventBatch.events must be an array");
    batch.events.reserve(events.value()->items.size());
    for (const auto& item : events.value()->items) {
        auto event = decodeEvent(item);
        if (!event.ok()) {
            if (event.status().code() == StatusCode::kNotFound) {
                // Unknown event type from a newer vLLM: skip, do not fail the batch.
                continue;
            }
            return event.status();
        }
        batch.events.push_back(std::move(event.value()));
    }

    if (top.size() == 3U) {
        // msgspec keeps the data_parallel_rank slot even when it is None
        // (verified against the encoder: omit_defaults only drops trailing
        // *fields*, and this one is emitted as nil), so accept nil as 0.
        if (std::holds_alternative<std::monostate>(top[2].inner())) {
            batch.data_parallel_rank = 0;
        } else {
            auto rank = asInt(top[2]);
            if (!rank.ok()) return invalid("KVEventBatch.data_parallel_rank must be an int or nil");
            batch.data_parallel_rank = rank.value();
        }
    }
    return batch;
}

}  // namespace infergate::kv_events
