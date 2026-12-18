// infer-kv-event-adapter: feeds vLLM KV cache events into the InferGate
// scheduler's learned prefix LRU.
//
// Why stdin and not ZMQ: libzmq is not a dependency of this repository, and
// the transport is the least interesting part of the adapter. The decoder
// and translator (the parts with logic) are in InferGate::kv_events and are
// unit-tested against bytes produced by real msgspec. This binary reads
// length-prefixed batches from stdin, so a shell loop with a Python
// one-liner, or `socat` wired to a ZMQ SUB socket, can drive the full path:
//
//   python3 emit_events.py | infer-kv-event-adapter --backend-id llama-a
//       --scheduler 127.0.0.1:19100
//
// Each batch is a 4-byte big-endian length followed by one msgpack
// KVEventBatch payload (exactly vLLM's third ZMQ frame).
//
// Exit code is non-zero if any batch fails to decode or any scheduler call
// fails, so a CI job can pipe a fixture through and assert on the output.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <stdexcept>
#include <thread>
#include <vector>

#include "infergate/kv_events/prefix_translator.h"
#include "infergate/kv_events/vllm_events.h"
#include "infergate/scheduler/scheduler_client.h"

namespace {

using infergate::kv_events::KvEventBatch;
using infergate::kv_events::PrefixMutation;
using infergate::kv_events::PrefixMutationKind;
using infergate::kv_events::TranslateStats;
using infergate::scheduler::PrefixBlocksResult;
using infergate::scheduler::SchedulerClient;

struct Options {
    std::string backend_id;
    std::string scheduler_host{"127.0.0.1"};
    std::uint16_t scheduler_port{19100};
    bool verbose{false};
};

void printUsage(std::string_view argv0) {
    std::cerr << "usage: " << argv0
              << " --backend-id ID [--scheduler HOST:PORT] [--verbose]\n"
              << "reads length-prefixed msgpack KVEventBatch frames from stdin\n";
}

std::optional<std::uint16_t> parsePort(std::string_view text) {
    unsigned long value = 0UL;
    if (text.empty() || text.size() > 5U) return std::nullopt;
    for (const char c : text) {
        if (c < '0' || c > '9') return std::nullopt;
        value = value * 10UL + static_cast<unsigned long>(c - '0');
    }
    if (value > 65535UL) return std::nullopt;
    return static_cast<std::uint16_t>(value);
}

std::optional<Options> parseArgs(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        const auto next = [&](std::string& into) -> bool {
            if (i + 1 >= argc) return false;
            into = argv[++i];
            return true;
        };
        if (arg == "--backend-id") {
            if (!next(options.backend_id)) return std::nullopt;
        } else if (arg == "--scheduler") {
            std::string endpoint;
            if (!next(endpoint)) return std::nullopt;
            const auto colon = endpoint.find(':');
            if (colon == std::string::npos) return std::nullopt;
            options.scheduler_host = endpoint.substr(0U, colon);
            const auto port = parsePort(endpoint.substr(colon + 1U));
            if (!port) return std::nullopt;
            options.scheduler_port = *port;
        } else if (arg == "--verbose") {
            options.verbose = true;
        } else if (arg == "--help" || arg == "-h") {
            printUsage(argv[0]);
            std::exit(0);
        } else {
            std::cerr << "unknown argument: " << arg << '\n';
            return std::nullopt;
        }
    }
    if (options.backend_id.empty()) {
        std::cerr << "--backend-id is required\n";
        return std::nullopt;
    }
    return options;
}

// Reads exactly `width` bytes. Returns nullopt on clean EOF at a boundary,
// throws on a partial read (a truncated frame is a producer bug).
std::optional<std::string> readExact(std::istream& in, std::size_t width) {
    std::string buffer(width, '\0');
    in.read(buffer.data(), static_cast<std::streamsize>(width));
    const auto got = static_cast<std::size_t>(in.gcount());
    if (got == 0U && width > 0U) return std::nullopt;
    if (got != width) {
        throw std::runtime_error("truncated frame: wanted " + std::to_string(width) +
                                 " bytes, got " + std::to_string(got));
    }
    return buffer;
}

std::optional<std::string> readFrame(std::istream& in) {
    auto prefix = readExact(in, 4U);
    if (!prefix) return std::nullopt;
    std::uint32_t length = 0U;
    for (std::size_t i = 0U; i < 4U; ++i) {
        length = (length << 8U) | static_cast<std::uint8_t>((*prefix)[i]);
    }
    if (length == 0U) return std::string{};
    if (length > 64U * 1024U * 1024U) {
        throw std::runtime_error("frame too large: " + std::to_string(length));
    }
    return readExact(in, length);
}

// Bridges SchedulerClient's RPC-loop callbacks onto the main thread so the
// CLI can apply mutations strictly in event order. Ordering matters: a
// BlockStored followed by BlockRemoved for the same block must reach the
// scheduler in that order.
class CompletionQueue {
  public:
    void push(nebula::base::Result<PrefixBlocksResult> result) {
        {
            std::lock_guard lock(mutex_);
            items_.push(std::move(result));
        }
        cv_.notify_one();
    }

    nebula::base::Result<PrefixBlocksResult> take() {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [&] { return !items_.empty(); });
        auto item = std::move(items_.front());
        items_.pop();
        return item;
    }

  private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::queue<nebula::base::Result<PrefixBlocksResult>> items_;
};

bool applyMutation(const SchedulerClient& client, const PrefixMutation& mutation,
                   CompletionQueue& queue, bool verbose) {
    const auto callback = [&queue](nebula::base::Result<PrefixBlocksResult> result) {
        queue.push(std::move(result));
    };
    // The client's methods are non-const; the const& is only to make the
    // call site read as "does not own the client".
    auto& mutable_client = const_cast<SchedulerClient&>(client);
    const char* verb = "remember";
    switch (mutation.kind) {
        case PrefixMutationKind::kRemember:
            mutable_client.rememberPrefixBlocks(mutation.report.backend_id,
                                                mutation.report.blocks, callback);
            break;
        case PrefixMutationKind::kForget:
            verb = "forget";
            mutable_client.forgetPrefixBlocks(mutation.report.backend_id,
                                              mutation.report.blocks, callback);
            break;
        case PrefixMutationKind::kClear:
            verb = "clear";
            mutable_client.clearPrefixBlocks(mutation.report.backend_id, callback);
            break;
    }
    auto result = queue.take();
    if (!result.ok()) {
        std::cerr << "scheduler call failed (" << verb << "): " << result.status().toString()
                  << '\n';
        return false;
    }
    const auto& value = result.value();
    if (verbose) {
        std::cout << "  " << verb << " backend=" << value.backend_id;
        if (mutation.kind != PrefixMutationKind::kClear) {
            std::cout << " blocks=" << mutation.report.blocks.size();
        }
        std::cout << " forgotten=" << value.forgotten << " remembered=" << value.remembered
                  << " remaining=" << value.remaining << '\n';
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const auto options = parseArgs(argc, argv);
    if (!options) {
        printUsage(argv[0]);
        return EXIT_FAILURE;
    }

    auto client = SchedulerClient::create(options->scheduler_host, options->scheduler_port,
                                          std::chrono::milliseconds(2000));
    client->start();

    TranslateStats stats;
    std::size_t failed_batches = 0U;
    std::size_t failed_calls = 0U;
    try {
        while (true) {
            const auto frame = readFrame(std::cin);
            if (!frame) break;
            auto batch = infergate::kv_events::decodeKvEventBatch(*frame);
            if (!batch.ok()) {
                std::cerr << "decode failed: " << batch.status().toString() << '\n';
                ++failed_batches;
                continue;
            }
            if (options->verbose) {
                std::cout << "batch ts=" << batch.value().ts << " events=" << batch.value().events.size()
                          << '\n';
            }
            // AllBlocksCleared is translated into a scheduler-side
            // ClearPrefixBlocks: the scheduler empties the backend's LRU
            // itself, so this process never needs a copy of it.
            const auto mutations = infergate::kv_events::translateBatch(
                batch.value(), options->backend_id, stats);
            CompletionQueue queue;
            for (const auto& mutation : mutations) {
                if (!applyMutation(*client, mutation, queue, options->verbose)) {
                    ++failed_calls;
                }
            }
        }
    } catch (const std::exception& error) {
        std::cerr << "fatal: " << error.what() << '\n';
        client->stop();
        return EXIT_FAILURE;
    }

    client->stop();
    std::cout << "batches=" << stats.batches << " events_seen=" << stats.events_seen
              << " applied=" << stats.events_applied
              << " skipped_offloaded=" << stats.skipped_offloaded
              << " skipped_unknown=" << stats.skipped_unknown
              << " failed_batches=" << failed_batches << " failed_calls=" << failed_calls << '\n';
    return (failed_batches == 0U && failed_calls == 0U) ? EXIT_SUCCESS : EXIT_FAILURE;
}
