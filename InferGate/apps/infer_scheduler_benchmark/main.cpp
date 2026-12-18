// Trace-driven load generator for the InferGate scheduler.
//
// Design rule: the simulator's KV state is ground truth and is NOT visible to
// the router. Each mock backend keeps its own block-level KV cache that is
// populated by actual prefills and evicted LRU, mimicking vLLM/SGLang
// automatic prefix caching. The aware policy only sees SchedulerCore's
// learned PrefixCacheLru, which it builds from completions. Round-robin and
// least-active see nothing. A prefix hit in the simulator therefore comes
// from where the request was actually routed, not from a table the router
// and the simulator both read -- that was the flaw in the previous version.
//
// Usage:
//   infer-scheduler-benchmark [--requests N] [--rate R] [--workload W]
//                             [--policy P] [--seed S] [--jsonl PATH]
//   W = multiturn | agentic | nosharing   (default multiturn)
//   P = all | round_robin | least_active | aware  (default all)
//   --rate R: Poisson arrivals at R req/s. Omit for the legacy paced burst.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <list>
#include <optional>
#include <queue>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "infergate/scheduler/scheduler_core.h"

namespace {

using infergate::scheduler::BackendInfo;
using infergate::scheduler::CompletionReport;
using infergate::scheduler::PickRequest;
using infergate::scheduler::SchedulerCore;

enum class Policy { kRoundRobin, kLeastActive, kAware };
enum class Workload { kMultiturn, kAgentic, kNoSharing };

struct CLI {
    std::size_t requests{2000U};
    double rate{0.0};  // 0 = legacy paced burst
    Workload workload{Workload::kMultiturn};
    bool run_round_robin{true};
    bool run_least_active{true};
    bool run_aware{true};
    std::uint64_t seed{20260911ULL};
    std::string jsonl_path;
};

// ---------------------------------------------------------------------------
// Ground-truth KV state per mock backend (invisible to the router)
// ---------------------------------------------------------------------------

constexpr std::size_t kTokensPerBlock = 16U;

class SimKvCache {
  public:
    explicit SimKvCache(std::size_t capacity_blocks)
        : capacity_(capacity_blocks) {}

    // Returns how many leading blocks of `blocks` are resident, then inserts
    // every block (LRU evicting). Mirrors an engine that reuses the longest
    // cached prefix and prefills the remainder.
    std::size_t prefill(const std::vector<std::uint64_t>& blocks) {
        std::size_t hit = 0U;
        for (const auto block : blocks) {
            const auto it = index_.find(block);
            if (it == index_.end()) break;
            touch(it);
            ++hit;
        }
        for (const auto block : blocks) insert(block);
        return hit;
    }

    [[nodiscard]] std::size_t size() const { return index_.size(); }

  private:
    using List = std::list<std::uint64_t>;
    using Index = std::unordered_map<std::uint64_t, List::iterator>;

    void touch(Index::iterator it) { order_.splice(order_.begin(), order_, it->second); }

    void insert(std::uint64_t block) {
        const auto [it, inserted] = index_.emplace(block, List::iterator{});
        if (!inserted) {
            touch(it);
            return;
        }
        order_.push_front(block);
        it->second = order_.begin();
        while (index_.size() > capacity_) {
            index_.erase(order_.back());
            order_.pop_back();
        }
    }

    std::size_t capacity_;
    List order_;
    Index index_;
};

// ---------------------------------------------------------------------------
// Workload
// ---------------------------------------------------------------------------

struct TraceRequest {
    double arrival_ms{0.0};
    std::size_t input_tokens{0U};
    std::size_t output_tokens{0U};
    std::vector<std::uint64_t> prefix_blocks;
    std::size_t session_id{0U};
    std::size_t turn{0U};
};

constexpr std::uint64_t kFnvOffset = 1469598103934665603ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

std::size_t blocksForTokens(std::size_t tokens) {
    return std::max<std::size_t>(1U, tokens / kTokensPerBlock);
}

// multiturn: sessions rotate through a bounded number of turns so the prompt
// length stays well under max_context_tokens. Turn k's block chain is turn
// k-1's chain plus a few new blocks (user+assistant exchange). The full chain
// is kept per session so every TraceRequest carries the complete prefix.
std::vector<TraceRequest> makeMultiturnFull(std::size_t count, std::mt19937_64& rng) {
    constexpr std::size_t kSessions = 40U;
    constexpr std::size_t kMaxTurns = 12U;  // 1500 + 250*11 = 4250 tokens peak
    std::vector<std::vector<std::uint64_t>> histories(kSessions);
    std::vector<std::size_t> turns(kSessions, 0U);
    std::uniform_int_distribution<std::uint64_t> salt(1U, ~0ULL);
    std::uniform_int_distribution<int> output_bucket(0, 99);
    std::vector<TraceRequest> trace;
    trace.reserve(count);
    for (std::size_t i = 0U; i < count; ++i) {
        const std::size_t session = i % kSessions;
        auto& history = histories[session];
        std::size_t turn = turns[session]++;
        if (turn >= kMaxTurns) {
            // Session ends; the next request on this slot starts a fresh
            // conversation with no shared history.
            history.clear();
            turns[session] = 1U;
            turn = 0U;
        }
        const std::size_t target = blocksForTokens(1500U + 250U * turn);
        std::uint64_t previous = history.empty() ? kFnvOffset : history.back();
        while (history.size() < target) {
            previous = (previous ^ salt(rng)) * kFnvPrime;
            history.push_back(previous);
        }
        TraceRequest request;
        request.session_id = session;
        request.turn = turn;
        request.input_tokens = 1500U + 250U * turn;
        const int ob = output_bucket(rng);
        request.output_tokens = ob < 60 ? 128U : (ob < 90 ? 256U : 512U);
        request.prefix_blocks = history;
        trace.push_back(std::move(request));
    }
    return trace;
}

// agentic: one long shared system prompt (same for every request), then a
// per-request divergent tool-call tail. Models "many agents, one tool spec".
std::vector<TraceRequest> makeAgentic(std::size_t count, std::mt19937_64& rng) {
    std::uniform_int_distribution<std::uint64_t> salt(1U, ~0ULL);
    std::uniform_int_distribution<int> output_bucket(0, 99);
    std::uniform_int_distribution<int> tail_bucket(0, 99);
    // Shared system: ~2k tokens.
    std::vector<std::uint64_t> shared;
    std::uint64_t previous = kFnvOffset;
    const std::size_t shared_blocks = blocksForTokens(2000U);
    for (std::size_t b = 0U; b < shared_blocks; ++b) {
        previous = (previous ^ salt(rng)) * kFnvPrime;
        shared.push_back(previous);
    }
    std::vector<TraceRequest> trace;
    trace.reserve(count);
    for (std::size_t i = 0U; i < count; ++i) {
        TraceRequest request;
        request.session_id = i;
        request.turn = 0U;
        request.prefix_blocks = shared;
        const int tb = tail_bucket(rng);
        const std::size_t tail_tokens = tb < 70 ? 256U : (tb < 95 ? 512U : 1024U);
        request.input_tokens = 2000U + tail_tokens;
        previous = shared.back();
        for (std::size_t b = 0U; b < blocksForTokens(tail_tokens); ++b) {
            previous = (previous ^ salt(rng)) * kFnvPrime;
            request.prefix_blocks.push_back(previous);
        }
        const int ob = output_bucket(rng);
        request.output_tokens = ob < 70 ? 128U : 256U;
        trace.push_back(std::move(request));
    }
    return trace;
}

// nosharing: every request is an independent prompt. Prefix awareness can
// only lose here (overhead, no hits); it must not lose by much.
std::vector<TraceRequest> makeNoSharing(std::size_t count, std::mt19937_64& rng) {
    std::uniform_int_distribution<std::uint64_t> salt(1U, ~0ULL);
    std::uniform_int_distribution<int> input_bucket(0, 99);
    std::uniform_int_distribution<int> output_bucket(0, 99);
    std::vector<TraceRequest> trace;
    trace.reserve(count);
    for (std::size_t i = 0U; i < count; ++i) {
        TraceRequest request;
        request.session_id = i;
        const int ib = input_bucket(rng);
        request.input_tokens = ib < 55 ? 768U : (ib < 85 ? 1536U : 3072U);
        const int ob = output_bucket(rng);
        request.output_tokens = ob < 60 ? 128U : (ob < 90 ? 256U : 512U);
        std::uint64_t previous = kFnvOffset;
        for (std::size_t b = 0U; b < blocksForTokens(request.input_tokens); ++b) {
            previous = (previous ^ salt(rng)) * kFnvPrime;
            request.prefix_blocks.push_back(previous);
        }
        trace.push_back(std::move(request));
    }
    return trace;
}

void assignArrivals(std::vector<TraceRequest>& trace, double rate, std::mt19937_64& rng) {
    if (rate > 0.0) {
        std::exponential_distribution<double> gap(rate / 1000.0);  // per ms
        double arrival = 0.0;
        for (auto& request : trace) {
            request.arrival_ms = arrival;
            arrival += gap(rng);
        }
        return;
    }
    // Legacy paced burst: deterministic, slightly front-loaded.
    std::uniform_real_distribution<double> jitter(0.0, 3.0);
    double arrival = 0.0;
    for (std::size_t i = 0U; i < trace.size(); ++i) {
        trace[i].arrival_ms = arrival;
        arrival += (i % 50U < 10U ? 2.0 : 8.0) + jitter(rng);
    }
}

// ---------------------------------------------------------------------------
// Simulation
// ---------------------------------------------------------------------------

struct CompletionEvent {
    double finish_ms{0.0};
    std::size_t backend_index{0U};
    std::string lease_id;
    double ttft_ms{0.0};
    std::size_t kv_tokens_held{0U};  // released when the request finishes
};

struct CompletionLater {
    bool operator()(const CompletionEvent& lhs, const CompletionEvent& rhs) const {
        return lhs.finish_ms > rhs.finish_ms;
    }
};

struct BackendRuntime {
    BackendInfo info;
    std::size_t active{0U};
    std::size_t kv_used_tokens{0U};
    SimKvCache kv;
};

struct RequestOutcome {
    std::size_t sequence{0U};
    std::size_t session_id{0U};
    std::size_t turn{0U};
    std::size_t backend_index{0U};
    double queue_ms{0.0};
    double ttft_ms{0.0};
    double e2e_ms{0.0};
    double router_affinity{0.0};
    double sim_hit_ratio{0.0};
    std::size_t input_tokens{0U};
    std::size_t output_tokens{0U};
};

struct Metrics {
    std::vector<double> queue_ms;
    std::vector<double> ttft_ms;
    std::vector<double> e2e_ms;
    std::vector<double> router_affinity;
    std::vector<double> sim_hit_ratio;
    std::size_t slo_hits{0U};
    std::vector<std::size_t> picks_per_backend;
    std::vector<RequestOutcome> outcomes;
};

std::vector<BackendInfo> makeBackends() {
    std::vector<BackendInfo> backends;
    for (std::size_t index = 0U; index < 3U; ++index) {
        BackendInfo backend;
        backend.backend_id = "backend-" + std::to_string(index);
        backend.host = "127.0.0.1";
        backend.port = static_cast<std::uint16_t>(9400U + index);
        backend.models = {"demo-llm"};
        backend.capacity = 12U;
        backend.ewma_ttft_ms = 85.0 + static_cast<double>(index) * 8.0;
        backend.capabilities.max_context_tokens = 32768U;
        backend.capabilities.max_output_tokens = 4096U;
        backend.capabilities.supports_streaming = true;
        backend.kv_cache_capacity_tokens = 48000U;
        backend.kv_cache_used_tokens = 7000U + index * 5000U;
        backends.push_back(std::move(backend));
    }
    return backends;
}

double percentile(std::vector<double> values, double q) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const double position = q * static_cast<double>(values.size() - 1U);
    const auto lower = static_cast<std::size_t>(std::floor(position));
    const auto upper = static_cast<std::size_t>(std::ceil(position));
    if (lower == upper) return values[lower];
    const double weight = position - static_cast<double>(lower);
    return values[lower] * (1.0 - weight) + values[upper] * weight;
}

double mean(const std::vector<double>& values) {
    if (values.empty()) return 0.0;
    double sum = 0.0;
    for (const double value : values) sum += value;
    return sum / static_cast<double>(values.size());
}

std::optional<std::size_t> chooseRoundRobin(const std::vector<BackendRuntime>& backends,
                                            std::size_t& cursor) {
    for (std::size_t offset = 0U; offset < backends.size(); ++offset) {
        const std::size_t index = (cursor + offset) % backends.size();
        if (backends[index].active < backends[index].info.capacity) {
            cursor = (index + 1U) % backends.size();
            return index;
        }
    }
    return std::nullopt;
}

std::optional<std::size_t> chooseLeastActive(const std::vector<BackendRuntime>& backends) {
    std::optional<std::size_t> best;
    double best_ratio = std::numeric_limits<double>::infinity();
    for (std::size_t index = 0U; index < backends.size(); ++index) {
        if (backends[index].active >= backends[index].info.capacity) continue;
        const double ratio = static_cast<double>(backends[index].active) /
                             static_cast<double>(backends[index].info.capacity);
        if (!best.has_value() || ratio < best_ratio ||
            (ratio == best_ratio && backends[index].info.backend_id <
                                      backends[*best].info.backend_id)) {
            best = index;
            best_ratio = ratio;
        }
    }
    return best;
}

Metrics runSimulation(Policy policy, const std::vector<TraceRequest>& trace,
                      const std::vector<BackendInfo>& configured,
                      std::uint64_t seed) {
    std::vector<BackendRuntime> backends;
    for (const auto& info : configured) {
        const std::size_t kv_blocks =
            info.kv_cache_capacity_tokens == 0U ? 4096U : info.kv_cache_capacity_tokens / kTokensPerBlock;
        backends.push_back({info, 0U, info.kv_cache_used_tokens, SimKvCache(kv_blocks)});
    }

    SchedulerCore aware_core(std::chrono::minutes(5));
    if (policy == Policy::kAware) {
        const auto status = aware_core.replaceBackends(configured);
        if (!status.ok()) throw std::runtime_error(status.toString());
    }

    std::mt19937_64 jitter_rng(seed ^ 0x9e3779b97f4a7c15ULL);
    std::priority_queue<CompletionEvent, std::vector<CompletionEvent>, CompletionLater> events;
    Metrics metrics;
    metrics.picks_per_backend.assign(backends.size(), 0U);
    std::size_t rr_cursor = 0U;

    const auto process_until = [&](double now) {
        while (!events.empty() && events.top().finish_ms <= now) {
            CompletionEvent event = events.top();
            events.pop();
            if (backends[event.backend_index].active > 0U) --backends[event.backend_index].active;
            // Live KV (this request's sequence + decode) is freed on finish.
            // Only the LRU-resident prefix blocks survive in SimKvCache.
            backends[event.backend_index].kv_used_tokens -=
                std::min(event.kv_tokens_held, backends[event.backend_index].kv_used_tokens);
            if (policy == Policy::kAware) {
                CompletionReport report;
                report.lease_id = event.lease_id;
                report.success = true;
                report.ttft_ms = static_cast<std::uint64_t>(std::llround(event.ttft_ms));
                const auto status = aware_core.completeLease(report);
                if (!status.ok()) throw std::runtime_error(status.toString());
            }
        }
    };

    for (std::size_t sequence = 0U; sequence < trace.size(); ++sequence) {
        const TraceRequest& request = trace[sequence];
        double dispatch_ms = request.arrival_ms;
        process_until(dispatch_ms);

        std::optional<std::size_t> selected;
        std::string lease_id;
        double router_affinity = 0.0;
        while (!selected.has_value()) {
            if (policy == Policy::kRoundRobin) {
                selected = chooseRoundRobin(backends, rr_cursor);
            } else if (policy == Policy::kLeastActive) {
                selected = chooseLeastActive(backends);
            } else {
                PickRequest pick;
                pick.model = "demo-llm";
                pick.request_id = "req-" + std::to_string(sequence);
                pick.estimated_input_tokens = request.input_tokens;
                pick.max_output_tokens = request.output_tokens;
                pick.requires_streaming = true;
                pick.prefix_blocks = request.prefix_blocks;
                auto result = aware_core.pickEndpoint(pick);
                if (result.ok()) {
                    for (std::size_t index = 0U; index < backends.size(); ++index) {
                        if (backends[index].info.backend_id == result.value().backend_id) {
                            selected = index;
                            lease_id = result.value().lease_id;
                            router_affinity = result.value().prefix_affinity;
                            break;
                        }
                    }
                }
            }
            if (!selected.has_value()) {
                if (events.empty()) throw std::runtime_error("no schedulable backend and no completion event");
                dispatch_ms = std::max(dispatch_ms, events.top().finish_ms);
                process_until(dispatch_ms);
            }
        }

        BackendRuntime& backend = backends[*selected];
        const std::size_t active_before = backend.active;

        // --- Simulator: ground-truth prefill against its own KV state -------
        const std::size_t hit_blocks = backend.kv.prefill(request.prefix_blocks);
        const double sim_hit_ratio = request.prefix_blocks.empty()
                                         ? 0.0
                                         : static_cast<double>(hit_blocks) /
                                               static_cast<double>(request.prefix_blocks.size());
        const std::size_t cached_tokens = hit_blocks * kTokensPerBlock;
        const std::size_t uncached_tokens =
            request.input_tokens > cached_tokens ? request.input_tokens - cached_tokens : 0U;

        const double base = backend.info.ewma_ttft_ms;
        const double prompt_cost = static_cast<double>(uncached_tokens) * 0.010;
        const double concurrency_cost = static_cast<double>(active_before) * 3.25;
        const std::size_t kv_after = backend.kv_used_tokens + uncached_tokens +
                                     request.output_tokens;        const double pressure = backend.info.kv_cache_capacity_tokens == 0U
                                    ? 0.0
                                    : static_cast<double>(kv_after) /
                                          static_cast<double>(backend.info.kv_cache_capacity_tokens);
        const double pressure_cost = std::max(0.0, pressure - 0.35) * 55.0;
        std::uniform_real_distribution<double> noise(-4.0, 4.0);
        const double ttft_service =
            std::max(8.0, base + prompt_cost + concurrency_cost + pressure_cost + noise(jitter_rng));

        const double decode_ms = static_cast<double>(request.output_tokens) * 0.32;
        const double service_ms = ttft_service + decode_ms;
        const double queue_ms = dispatch_ms - request.arrival_ms;
        const double observed_ttft = queue_ms + ttft_service;
        const double observed_e2e = queue_ms + service_ms;

        ++backend.active;
        const std::size_t kv_tokens_held = uncached_tokens + request.output_tokens;
        backend.kv_used_tokens += kv_tokens_held;
        ++metrics.picks_per_backend[*selected];
        if (observed_ttft <= 160.0) ++metrics.slo_hits;
        metrics.queue_ms.push_back(queue_ms);
        metrics.ttft_ms.push_back(observed_ttft);
        metrics.e2e_ms.push_back(observed_e2e);
        metrics.router_affinity.push_back(router_affinity);
        metrics.sim_hit_ratio.push_back(sim_hit_ratio);
        metrics.outcomes.push_back(RequestOutcome{sequence, request.session_id, request.turn,
                                                   *selected, queue_ms, observed_ttft, observed_e2e,
                                                   router_affinity, sim_hit_ratio,
                                                   request.input_tokens, request.output_tokens});
        events.push(CompletionEvent{dispatch_ms + service_ms, *selected, std::move(lease_id),
                                    ttft_service, kv_tokens_held});
    }

    return metrics;
}

void printMetrics(std::string_view name, const Metrics& metrics) {
    const double count = static_cast<double>(metrics.ttft_ms.size());
    const double slo_rate = count == 0.0 ? 0.0 : static_cast<double>(metrics.slo_hits) / count * 100.0;
    std::cout << std::left << std::setw(14) << name
              << " ttft_p50=" << std::setw(8) << std::fixed << std::setprecision(2)
              << percentile(metrics.ttft_ms, 0.50)
              << " ttft_p95=" << std::setw(8) << percentile(metrics.ttft_ms, 0.95)
              << " ttft_p99=" << std::setw(8) << percentile(metrics.ttft_ms, 0.99)
              << " e2e_p95=" << std::setw(8) << percentile(metrics.e2e_ms, 0.95)
              << " sim_hit=" << std::setw(6) << std::setprecision(1) << mean(metrics.sim_hit_ratio) * 100.0 << "%"
              << " router_aff=" << std::setw(6) << std::setprecision(3) << mean(metrics.router_affinity)
              << " slo160=" << std::setw(6) << std::setprecision(1) << slo_rate << "%"
              << " picks=";
    for (std::size_t i = 0U; i < metrics.picks_per_backend.size(); ++i) {
        if (i > 0U) std::cout << '/';
        std::cout << metrics.picks_per_backend[i];
    }
    std::cout << '\n';
    std::cout.unsetf(std::ios::fixed);
}

void writeJsonl(const std::string& path, const std::string& policy_name,
                const Metrics& metrics) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    std::ofstream out(path, std::ios::app);
    if (!out) throw std::runtime_error("cannot open jsonl: " + path);
    for (const auto& o : metrics.outcomes) {
        out << "{\"policy\":\"" << policy_name << "\",\"seq\":" << o.sequence
            << ",\"session\":" << o.session_id << ",\"turn\":" << o.turn
            << ",\"backend\":" << o.backend_index
            << ",\"queue_ms\":" << o.queue_ms << ",\"ttft_ms\":" << o.ttft_ms
            << ",\"e2e_ms\":" << o.e2e_ms << ",\"router_affinity\":" << o.router_affinity
            << ",\"sim_hit_ratio\":" << o.sim_hit_ratio
            << ",\"input_tokens\":" << o.input_tokens
            << ",\"output_tokens\":" << o.output_tokens << "}\n";
    }
}

// ---------------------------------------------------------------------------
// CLI
// ---------------------------------------------------------------------------

void usage(const char* argv0) {
    std::cerr << "usage: " << argv0
              << " [--requests N] [--rate R] [--workload multiturn|agentic|nosharing]"
                 " [--policy all|round_robin|least_active|aware] [--seed S] [--jsonl PATH]\n";
}

std::optional<CLI> parse(int argc, char** argv) {
    CLI cli;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const auto next = [&](std::string_view name) -> std::string_view {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << name << '\n';
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--requests") {
            cli.requests = std::stoull(std::string(next(arg)));
        } else if (arg == "--rate") {
            cli.rate = std::stod(std::string(next(arg)));
        } else if (arg == "--workload") {
            const std::string_view value = next(arg);
            if (value == "multiturn") cli.workload = Workload::kMultiturn;
            else if (value == "agentic") cli.workload = Workload::kAgentic;
            else if (value == "nosharing") cli.workload = Workload::kNoSharing;
            else { std::cerr << "unknown workload: " << value << '\n'; return std::nullopt; }
        } else if (arg == "--policy") {
            const std::string_view value = next(arg);
            cli.run_round_robin = cli.run_least_active = cli.run_aware = false;
            if (value == "all") cli.run_round_robin = cli.run_least_active = cli.run_aware = true;
            else if (value == "round_robin") cli.run_round_robin = true;
            else if (value == "least_active") cli.run_least_active = true;
            else if (value == "aware") cli.run_aware = true;
            else { std::cerr << "unknown policy: " << value << '\n'; return std::nullopt; }
        } else if (arg == "--seed") {
            cli.seed = std::stoull(std::string(next(arg)));
        } else if (arg == "--jsonl") {
            cli.jsonl_path = std::string(next(arg));
        } else if (arg == "-h" || arg == "--help") {
            usage(argv[0]);
            std::exit(0);
        } else if (arg.size() > 0U && arg[0] == '-') {
            std::cerr << "unknown flag: " << arg << '\n';
            usage(argv[0]);
            return std::nullopt;
        } else {
            // Legacy positional: request count.
            cli.requests = std::stoull(std::string(arg));
        }
    }
    if (cli.requests == 0U) {
        std::cerr << "request count must be > 0\n";
        return std::nullopt;
    }
    return cli;
}

}  // namespace

int main(int argc, char** argv) {
    const auto cli = parse(argc, argv);
    if (!cli.has_value()) return 2;

    try {
        const auto configured = makeBackends();
        std::mt19937_64 workload_rng(cli->seed);
        std::vector<TraceRequest> trace;
        switch (cli->workload) {
            case Workload::kMultiturn: trace = makeMultiturnFull(cli->requests, workload_rng); break;
            case Workload::kAgentic: trace = makeAgentic(cli->requests, workload_rng); break;
            case Workload::kNoSharing: trace = makeNoSharing(cli->requests, workload_rng); break;
        }
        assignArrivals(trace, cli->rate, workload_rng);

        const char* workload_name = cli->workload == Workload::kMultiturn ? "multiturn"
                                   : cli->workload == Workload::kAgentic  ? "agentic"
                                                                        : "nosharing";
        std::cout << "workload=" << workload_name << " requests=" << cli->requests
                  << " arrival=" << (cli->rate > 0.0 ? "poisson" : "paced_burst");
        if (cli->rate > 0.0) std::cout << " rate=" << cli->rate << "/s";
        std::cout << " seed=" << cli->seed << " ttft_slo_ms=160\n";

        if (cli->run_round_robin) {
            const auto m = runSimulation(Policy::kRoundRobin, trace, configured, cli->seed);
            printMetrics("round_robin", m);
            if (!cli->jsonl_path.empty()) writeJsonl(cli->jsonl_path, "round_robin", m);
        }
        if (cli->run_least_active) {
            const auto m = runSimulation(Policy::kLeastActive, trace, configured, cli->seed);
            printMetrics("least_active", m);
            if (!cli->jsonl_path.empty()) writeJsonl(cli->jsonl_path, "least_active", m);
        }
        if (cli->run_aware) {
            const auto m = runSimulation(Policy::kAware, trace, configured, cli->seed);
            printMetrics("aware", m);
            if (!cli->jsonl_path.empty()) writeJsonl(cli->jsonl_path, "aware", m);
        }
        std::cout << "NOTE: synthetic deterministic LLM-like workload; not a real GPU/llama.cpp benchmark.\n";
    } catch (const std::exception& error) {
        std::cerr << "benchmark failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
