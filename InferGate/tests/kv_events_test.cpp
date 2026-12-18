#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <variant>
#include <vector>

#include "infergate/kv_events/msgpack.h"
#include "infergate/kv_events/prefix_translator.h"
#include "infergate/kv_events/vllm_events.h"
#include "test_support.h"

namespace {

using infergate::kv_events::BlockHash;
using infergate::kv_events::KvEventKind;
using infergate::kv_events::PrefixMutationKind;
using infergate::kv_events::TranslateStats;

std::string unhex(const std::string& hex) {
    std::string out;
    out.reserve(hex.size() / 2U);
    for (std::size_t i = 0U; i + 1U < hex.size(); i += 2U) {
        out.push_back(static_cast<char>(std::stoul(hex.substr(i, 2U), nullptr, 16)));
    }
    return out;
}

// INFERGATE_CHECK is a single-argument macro, so a braced list with a comma
// cannot appear inside it. Build the expected vector out of line instead.
std::vector<std::uint64_t> blocks(std::initializer_list<std::uint64_t> values) {
    return std::vector<std::uint64_t>(values);
}

// Every fixture below was produced by msgspec.msgpack.Encoder() in a Python
// process, using the exact Struct definitions vLLM publishes in
// vllm.distributed.kv_events. Nothing here is hand-assembled msgpack.

// Two BlockStored (medium=GPU, two blocks) + one BlockStored (medium=CPU,
// one block). The CPU block is an offload tier and must be skipped.
const char* const kBatch1 =
    "93cb41d954fc402000009288a474797065ab426c6f636b53746f726564ac626c6f636b5f68617368657392c420aaaaaa"
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaac420bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
    "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb1706172656e745f626c6f636b5f68617368c420aaaaaaaaaaaaaaaaaaaaaaaaaa"
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa9746f6b656e5f696473dc0020000102030405060708090a0b0c0d0e0f"
    "101112131415161718191a1b1c1d1e1faa626c6f636b5f73697a6510a76c6f72615f6964c0a66d656469756da3475055"
    "a96c6f72615f6e616d65c088a474797065ab426c6f636b53746f726564ac626c6f636b5f68617368657391c420cccccc"
    "ccccccccccccccccccccccccccccccccccccccccccccccccccccccccccb1706172656e745f626c6f636b5f68617368c0"
    "a9746f6b656e5f69647393010203aa626c6f636b5f73697a6510a76c6f72615f6964c0a66d656469756da3435055a96c"
    "6f72615f6e616d65c0c0";

// One BlockRemoved + one unknown event type from a newer vLLM. The unknown
// must be skipped, not fail the batch.
const char* const kBatch2 =
    "93cb41d954fc404000009283a474797065ac426c6f636b52656d6f766564ac626c6f636b5f68617368657391c420aaaa"
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa66d656469756dc082a474797065af536f6d"
    "654675747572654576656e74a3666f6f07c0";

// AllBlocksCleared with data_parallel_rank=2 present (3-element top array).
const char* const kBatch3 =
    "93cb41d954fc409000009181a474797065b0416c6c426c6f636b73436c656172656402";

// Int-mode hashes (VLLM_KV_EVENTS_USE_INT_BLOCK_HASHES=1): 0x0123456789abcdef,
// 0, and UINT64_MAX (which exceeds INT64_MAX and must survive the bit-preserving
// int64 round trip).
const char* const kBatch4 =
    "93cb41d954fc40c000009188a474797065ab426c6f636b53746f726564ac626c6f636b5f68617368657393cf01234567"
    "89abcdef00cfffffffffffffffffb1706172656e745f626c6f636b5f68617368c0a9746f6b656e5f696473920102aa62"
    "6c6f636b5f73697a6508a76c6f72615f6964c0a66d656469756dc0a96c6f72615f6e616d65c0c0";

}  // namespace

int main() {
    using infergate::kv_events::compressBlockHash;
    using infergate::kv_events::decodeKvEventBatch;
    using infergate::kv_events::decodeMsgpack;
    using infergate::kv_events::translateBatch;

    const std::string aa32(32U, static_cast<char>(0xaa));
    const std::string bb32(32U, static_cast<char>(0xbb));
    const std::string cc32(32U, static_cast<char>(0xcc));
    const std::uint64_t id_aa = compressBlockHash(BlockHash{aa32});
    const std::uint64_t id_bb = compressBlockHash(BlockHash{bb32});
    const std::uint64_t id_cc = compressBlockHash(BlockHash{cc32});
    INFERGATE_CHECK(id_aa == 0xaaaaaaaaaaaaaaaaULL);
    INFERGATE_CHECK(id_bb == 0xbbbbbbbbbbbbbbbbULL);
    INFERGATE_CHECK(id_cc == 0xccccccccccccccccULL);
    // Only the first 8 bytes matter; a differing tail is the same key.
    std::string aa_tail = aa32;
    aa_tail[31] = 0x01;
    INFERGATE_CHECK(compressBlockHash(BlockHash{aa_tail}) == id_aa);

    // ---- msgpack primitives --------------------------------------------
    // fixint, negative fixint, uint8/16/32/64, int8, nil, bool, fixstr, bin8,
    // fixarray, fixmap. Each is a hand-written byte sequence of the spec, so
    // this section pins the decoder against the format itself. Written as
    // hex strings rather than \x literals because "\x03abc" would be parsed
    // as the escape \x03a.
    using infergate::kv_events::asArray;
    using infergate::kv_events::asBinary;
    using infergate::kv_events::asDouble;
    using infergate::kv_events::asInt;
    using infergate::kv_events::asMap;
    using infergate::kv_events::asString;
    const auto dec = [&](const char* hex) { return decodeMsgpack(unhex(hex)).value(); };
    INFERGATE_CHECK(asInt(dec("2a")).value() == 42);          // positive fixint
    INFERGATE_CHECK(asInt(dec("ff")).value() == -1);          // negative fixint
    INFERGATE_CHECK(asInt(dec("ccff")).value() == 255);       // uint8
    INFERGATE_CHECK(asInt(dec("cd0100")).value() == 256);     // uint16
    INFERGATE_CHECK(asInt(dec("d080")).value() == -128);      // int8
    INFERGATE_CHECK(asInt(dec("d38000000000000000")).value() == INT64_MIN);  // int64
    INFERGATE_CHECK(asInt(dec("cf7fffffffffffffff")).value() == INT64_MAX);  // uint64
    INFERGATE_CHECK(std::holds_alternative<std::monostate>(dec("c0").inner()));  // nil
    INFERGATE_CHECK(std::holds_alternative<bool>(dec("c3").inner()));           // true
    INFERGATE_CHECK(asInt(dec("c3")).status().code() ==
                    nebula::base::StatusCode::kInvalidArgument);  // bool is not int
    INFERGATE_CHECK(asString(dec("a3616263")).value() == "abc");   // fixstr
    INFERGATE_CHECK(asBinary(dec("c403616263")).value() == "abc"); // bin8
    INFERGATE_CHECK(asBinary(dec("a3616263")).status().code() ==
                    nebula::base::StatusCode::kInvalidArgument);  // str is not bin
    INFERGATE_CHECK(asArray(dec("93010203")).value()->items.size() == 3U);  // fixarray
    INFERGATE_CHECK(asDouble(dec("cb3ff0000000000000")).value() == 1.0);  // float64
    INFERGATE_CHECK(asDouble(dec("ca3f800000")).value() == 1.0F);           // float32
    // map with str keys (fixmap 1: {"k": 1})
    INFERGATE_CHECK(asMap(dec("81a16b01")).value()->entries.at("k").inner().index() == 2U);
    // Truncated / malformed inputs must fail, never read past the end.
    INFERGATE_CHECK(!decodeMsgpack("").ok());
    INFERGATE_CHECK(!decodeMsgpack(unhex("c4106162")).ok());        // bin longer than buffer
    INFERGATE_CHECK(!decodeMsgpack(unhex("dc001001")).ok());        // array count > buffer
    INFERGATE_CHECK(!decodeMsgpack(unhex("0102")).ok());            // trailing bytes
    INFERGATE_CHECK(!decodeMsgpack(unhex("c700")).ok());            // ext8 unsupported
    INFERGATE_CHECK(!decodeMsgpack(unhex("810102")).ok());          // non-str map key
    INFERGATE_CHECK(!decodeMsgpack(unhex("d4")).ok());              // fixext1 unsupported
    // Nesting is bounded. vLLM frames are four levels deep; a buffer of N
    // fixarray bytes used to build N readValue stack frames and overflow the
    // stack before the length guards could fire. 16 levels is accepted (the
    // bound is not so tight that a real frame with one extra wrapper breaks),
    // 17 is rejected, and a hostile 1000-deep chain fails cleanly instead of
    // crashing the adapter.
    std::string nested_ok(16U, static_cast<char>(0x91));
    nested_ok.push_back('\x01');
    INFERGATE_CHECK(decodeMsgpack(nested_ok).ok());
    std::string nested_too_deep(17U, static_cast<char>(0x91));
    nested_too_deep.push_back('\x01');
    INFERGATE_CHECK(!decodeMsgpack(nested_too_deep).ok());
    std::string nested_hostile(1000U, static_cast<char>(0x91));
    nested_hostile.push_back('\x01');
    INFERGATE_CHECK(!decodeMsgpack(nested_hostile).ok());
    // The same bound applies to maps and mixed nesting.
    std::string nested_map_too_deep(17U, static_cast<char>(0x81));
    nested_map_too_deep.append(1U, '\xa1').append(1U, 'k');
    INFERGATE_CHECK(!decodeMsgpack(nested_map_too_deep).ok());

    // ---- batch 1: two GPU stores coalesce into ONE remember ------------
    auto batch1 = decodeKvEventBatch(unhex(kBatch1));
    INFERGATE_CHECK(batch1.ok());
    INFERGATE_CHECK(batch1.value().ts == 1700000000.5);
    INFERGATE_CHECK(batch1.value().events.size() == 2U);
    INFERGATE_CHECK(batch1.value().events[0].kind == KvEventKind::kBlockStored);
    INFERGATE_CHECK(batch1.value().events[0].block_hashes.size() == 2U);
    INFERGATE_CHECK(batch1.value().events[0].block_hashes[0].raw == aa32);
    INFERGATE_CHECK(batch1.value().events[0].block_hashes[1].raw == bb32);
    INFERGATE_CHECK(batch1.value().events[0].token_ids.size() == 32U);
    INFERGATE_CHECK(batch1.value().events[0].token_ids[31] == 31);
    INFERGATE_CHECK(batch1.value().events[0].block_size == 16U);
    INFERGATE_CHECK(batch1.value().events[0].medium == "GPU");
    INFERGATE_CHECK(batch1.value().events[1].medium == "CPU");
    // msgspec emits the dp_rank slot as nil when unset (verified against the
    // encoder), not omitted; the decoder maps that to 0.
    INFERGATE_CHECK(batch1.value().data_parallel_rank == 0);

    // A 2-element top array (dp_rank slot absent entirely) is also legal.
    infergate::kv_events::Array two;
    two.items.emplace_back(1.0);
    infergate::kv_events::Array empty_events;
    two.items.emplace_back(std::move(empty_events));
    auto two_ok = infergate::kv_events::decodeKvEventBatchFromValue(infergate::kv_events::Value(std::move(two)));
    INFERGATE_CHECK(two_ok.ok());
    INFERGATE_CHECK(two_ok.value().events.empty());
    INFERGATE_CHECK(two_ok.value().data_parallel_rank == 0);

    TranslateStats stats1;
    auto mutations1 = translateBatch(batch1.value(), "llama-a", stats1);
    INFERGATE_CHECK(mutations1.size() == 1U);
    INFERGATE_CHECK(mutations1[0].kind == PrefixMutationKind::kRemember);
    INFERGATE_CHECK(mutations1[0].report.backend_id == "llama-a");
    INFERGATE_CHECK(mutations1[0].report.blocks == blocks({id_aa, id_bb}));
    INFERGATE_CHECK(stats1.batches == 1U);
    INFERGATE_CHECK(stats1.events_seen == 2U);
    INFERGATE_CHECK(stats1.events_applied == 1U);
    INFERGATE_CHECK(stats1.skipped_offloaded == 1U);

    // ---- batch 2: BlockRemoved -> forget; unknown type skipped ---------
    auto batch2 = decodeKvEventBatch(unhex(kBatch2));
    INFERGATE_CHECK(batch2.ok());
    INFERGATE_CHECK(batch2.value().events.size() == 1U);  // unknown dropped
    INFERGATE_CHECK(batch2.value().events[0].kind == KvEventKind::kBlockRemoved);
    INFERGATE_CHECK(batch2.value().events[0].block_hashes[0].raw == aa32);
    TranslateStats stats2;
    auto mutations2 = translateBatch(batch2.value(), "llama-a", stats2);
    INFERGATE_CHECK(mutations2.size() == 1U);
    INFERGATE_CHECK(mutations2[0].kind == PrefixMutationKind::kForget);
    INFERGATE_CHECK(mutations2[0].report.blocks == std::vector<std::uint64_t>{id_aa});
    INFERGATE_CHECK(stats2.skipped_unknown == 0U);  // decoder already dropped it
    INFERGATE_CHECK(stats2.events_applied == 1U);

    // ---- batch 3: AllBlocksCleared with dp_rank ------------------------
    auto batch3 = decodeKvEventBatch(unhex(kBatch3));
    INFERGATE_CHECK(batch3.ok());
    INFERGATE_CHECK(batch3.value().data_parallel_rank == 2);
    INFERGATE_CHECK(batch3.value().events.size() == 1U);
    INFERGATE_CHECK(batch3.value().events[0].kind == KvEventKind::kAllBlocksCleared);
    // The clear becomes ONE kClear mutation addressed by backend only: the
    // scheduler empties its own LRU, so the adapter never enumerates blocks
    // and there is no read-then-forget race with concurrent BlockStored.
    TranslateStats stats3;
    auto mutations3 = translateBatch(batch3.value(), "llama-a", stats3);
    INFERGATE_CHECK(mutations3.size() == 1U);
    INFERGATE_CHECK(mutations3[0].kind == PrefixMutationKind::kClear);
    INFERGATE_CHECK(mutations3[0].report.backend_id == "llama-a");
    INFERGATE_CHECK(mutations3[0].report.blocks.empty());
    INFERGATE_CHECK(stats3.events_applied == 1U);

    // ---- clear ordering: pending work must land BEFORE the clear ---------
    // store, clear, store in one batch -> remember, clear, remember. A
    // remember emitted after the clear it preceded would resurrect blocks
    // the engine no longer holds.
    infergate::kv_events::KvEventBatch around_clear;
    infergate::kv_events::KvEvent pre_store;
    pre_store.kind = KvEventKind::kBlockStored;
    pre_store.block_hashes = {BlockHash{aa32}};
    pre_store.token_ids = {1, 2};
    pre_store.block_size = 2U;
    pre_store.medium = "GPU";
    infergate::kv_events::KvEvent clear_event;
    clear_event.kind = KvEventKind::kAllBlocksCleared;
    infergate::kv_events::KvEvent post_store = pre_store;
    around_clear.events = {pre_store, clear_event, post_store};
    TranslateStats stats_clear;
    auto mutations_clear = translateBatch(around_clear, "llama-a", stats_clear);
    INFERGATE_CHECK(mutations_clear.size() == 3U);
    INFERGATE_CHECK(mutations_clear[0].kind == PrefixMutationKind::kRemember);
    INFERGATE_CHECK(mutations_clear[1].kind == PrefixMutationKind::kClear);
    INFERGATE_CHECK(mutations_clear[2].kind == PrefixMutationKind::kRemember);
    INFERGATE_CHECK(mutations_clear[0].report.blocks == blocks({id_aa}));
    INFERGATE_CHECK(mutations_clear[2].report.blocks == blocks({id_aa}));
    INFERGATE_CHECK(stats_clear.events_applied == 3U);

    // ---- batch 4: int-mode hashes --------------------------------------
    auto batch4 = decodeKvEventBatch(unhex(kBatch4));
    INFERGATE_CHECK(batch4.ok());
    INFERGATE_CHECK(batch4.value().events.size() == 1U);
    const auto& stored4 = batch4.value().events[0];
    INFERGATE_CHECK(stored4.kind == KvEventKind::kBlockStored);
    INFERGATE_CHECK(stored4.block_hashes.size() == 3U);
    INFERGATE_CHECK(compressBlockHash(stored4.block_hashes[0]) == 0x0123456789abcdefULL);
    INFERGATE_CHECK(compressBlockHash(stored4.block_hashes[1]) == 0ULL);
    INFERGATE_CHECK(compressBlockHash(stored4.block_hashes[2]) == 0xffffffffffffffffULL);
    INFERGATE_CHECK(stored4.block_size == 8U);
    TranslateStats stats4;
    auto mutations4 = translateBatch(batch4.value(), "llama-a", stats4);
    INFERGATE_CHECK(mutations4.size() == 1U);
    INFERGATE_CHECK(mutations4[0].kind == PrefixMutationKind::kRemember);
    INFERGATE_CHECK(mutations4[0].report.blocks ==
                    (blocks({0x0123456789abcdefULL, 0ULL, 0xffffffffffffffffULL})));

    // ---- ordering: store then remove must be remember then forget ------
    // Built from Value trees since msgspec would never emit a contradictory
    // pair in one batch, but a real feed can deliver them across batches and
    // the adapter must not reorder.
    infergate::kv_events::KvEventBatch mixed;
    infergate::kv_events::KvEvent store;
    store.kind = KvEventKind::kBlockStored;
    store.block_hashes = {BlockHash{aa32}};
    store.token_ids = {1, 2};
    store.block_size = 2U;
    store.medium = "GPU";
    infergate::kv_events::KvEvent remove;
    remove.kind = KvEventKind::kBlockRemoved;
    remove.block_hashes = {BlockHash{aa32}};
    mixed.events = {store, remove};
    TranslateStats stats5;
    auto mutations5 = translateBatch(mixed, "llama-a", stats5);
    INFERGATE_CHECK(mutations5.size() == 2U);
    INFERGATE_CHECK(mutations5[0].kind == PrefixMutationKind::kRemember);
    INFERGATE_CHECK(mutations5[1].kind == PrefixMutationKind::kForget);
    INFERGATE_CHECK(mutations5[0].report.blocks == mutations5[1].report.blocks);

    std::cout << "kv_events_test passed\n";
    return EXIT_SUCCESS;
}
