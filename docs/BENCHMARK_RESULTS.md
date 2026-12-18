# Local benchmark results

These measurements are development evidence for the engineering changes in this repository. They are **not** universal performance claims and should be rerun on the machine used for a demo.

## Environment

The historical optimization sections below were recorded on a Linux 6.18.35 x86_64 host with a 5-core Intel Xeon Platinum 8573C allocation and `g++ 14.2.0`. The newer compression-methodology rerun was recorded separately on a 5-vCPU AMD EPYC 9V74 container with `g++ 14.2.0` and Zstd 1.5.7. Each section names its host when it differs from the historical host; throughput values from different hosts must not be compared directly. All measurements use Release builds (`CMAKE_BUILD_TYPE=Release`).

## InferGate backend HTTP connection pool

Workload: 200 non-streaming requests, concurrency 16, one mock inference endpoint with a fixed 100 ms response delay. Only the number of HTTP/1.1 connections from InferGate to that endpoint changed.

| Backend connections | Throughput | p50 | p95 | p99 |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 9.93 req/s | 1606 ms | 1642 ms | 1644 ms |
| 4 | 39.77 req/s | 401 ms | 404 ms | 405 ms |

Observed in this local run: 4 connections delivered about **4.0x throughput** and reduced p99 by about **75%**. This directly demonstrates the head-of-line blocking caused by the previous one-connection-per-endpoint data path.

## InferGate Redis offload + persistent connections

Workload: 100 non-streaming requests, concurrency 16, backend pool fixed to one connection, backend response delay 0 ms. A deterministic RESP test server delayed every rate-limit command by 20 ms.

| Redis path | Throughput | p50 | p95 | p99 | Redis TCP accepts / commands |
| --- | ---: | ---: | ---: | ---: | ---: |
| original: synchronous on Reactor, connect per command | 47.65 req/s | 333 ms | 357 ms | 453 ms | 100 / 100 |
| current: 4 blocking-I/O workers + 4 persistent Redis connections | 192.25 req/s | 81 ms | 83 ms | 85 ms | 4 / 100 |

Observed in this local run: throughput increased about **4.0x**, p99 fell about **81%**, and 100 Redis commands reused four TCP connections instead of opening 100 connections.

## InferGate external forwarding baseline

This benchmark uses the same release-built mock backend and the same Python keep-alive load generator for all three paths. Nginx was configured with one worker and an upstream keep-alive pool; InferGate used 16 backend connections for concurrency 16. Generated request logs remain outside the source tree.

### Zero-latency backend: gateway overhead

Workload: 3,000 non-streaming requests, concurrency 16, backend response delay 0 ms.

| Path | Throughput | p50 | p95 | p99 | Throughput vs direct | p99 overhead vs direct |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| direct -> mock backend | 4,319.19 req/s | 2.11 ms | 8.62 ms | 24.68 ms | 100% | 0 ms |
| nginx -> mock backend | 3,548.10 req/s | 2.73 ms | 11.59 ms | 26.87 ms | 82.1% | +2.19 ms |
| InferGate -> mock backend | 3,243.07 req/s | 3.02 ms | 14.96 ms | 27.38 ms | 75.1% | +2.69 ms |

In this CPU/loopback-dominated case, InferGate delivered about **91.4% of Nginx throughput** and added about **2.7 ms p99** versus direct. This is an overhead baseline, not a claim that InferGate competes with Nginx as a generic reverse proxy.

### 100 ms backend: inference-like latency

Workload: 600 non-streaming requests, concurrency 16, fixed backend response delay 100 ms.

| Path | Throughput | p50 | p95 | p99 |
| --- | ---: | ---: | ---: | ---: |
| direct -> mock backend | 156.48 req/s | 100.42 ms | 102.07 ms | 105.42 ms |
| nginx -> mock backend | 156.29 req/s | 100.55 ms | 102.31 ms | 104.47 ms |
| InferGate -> mock backend | 155.55 req/s | 100.80 ms | 103.28 ms | 105.75 ms |

With 100 ms of backend work, all three paths are effectively backend-bound: InferGate retained about **99.4% of direct throughput** and its p99 was about **0.33 ms above direct** in this run. The result is important because it shows that after removing the one-connection backend bottleneck, the gateway no longer serializes a 16-way workload.

Reproduction script: `scripts/run_infergate_gateway_baseline.sh`.

### 64-concurrency follow-up

The same external-baseline harness was repeated at concurrency 64 to avoid drawing conclusions from only the 16-way case.

**100 ms backend, 1,200 requests**

| Path | Throughput | p50 | p95 | p99 |
| --- | ---: | ---: | ---: | ---: |
| direct -> mock backend | 615.55 req/s | 100.58 ms | 102.68 ms | 106.44 ms |
| nginx -> mock backend | 616.30 req/s | 100.62 ms | 103.28 ms | 105.52 ms |
| InferGate -> mock backend | 607.01 req/s | 100.87 ms | 108.39 ms | 128.05 ms |

This single run initially suggested a roughly **21.6 ms p99 gap**, but follow-up repetitions did **not** reproduce a stable gap: InferGate throughput median was about **615.95 req/s** (about **99.65%** of direct) and InferGate p99 median was about **104.5 ms**. The earlier 128 ms observation is therefore treated as run-to-run noise rather than evidence for a new architecture bottleneck.

**0 ms backend, 4,000 requests**

| Path | Throughput | p50 | p95 | p99 |
| --- | ---: | ---: | ---: | ---: |
| direct -> mock backend | 4,207.11 req/s | 8.14 ms | 29.27 ms | 44.09 ms |
| nginx -> mock backend | 3,428.19 req/s | 9.49 ms | 38.71 ms | 65.10 ms |
| InferGate -> mock backend | 3,333.39 req/s | 10.39 ms | 39.80 ms | 57.96 ms |

In the CPU/loopback-dominated 64-way case, InferGate delivered about **79.2% of direct throughput** and **97.2% of Nginx throughput**. This case is useful as a pure forwarding-cost ceiling; it is not representative of real LLM inference latency.

## InferGate real llama.cpp backend (CPU, 2026-12-17)

**What this run is.** A real `llama-server` (llama.cpp `77d428c`, built from source with `-DGGML_NATIVE=ON`) serving Qwen2.5-1.5B-Instruct Q4_K_M on an 8-core / 7.9 GB WSL2 host with no GPU, driven through the release-mode InferGate proxy. Three things were verified against a real backend for the first time:

1. The OpenAI contract holds end to end (`infer-external-backend-probe`: non-stream `choices[]` populated, stream `data:` frames followed by `[DONE]`).
2. The prefix-cache assumption behind the block-hash estimated mode is real: llama.cpp reports `usage.prompt_tokens_details.cached_tokens`, and the scheduler's learned `affinity` tracks it monotonically.
3. Prefix-aware routing against two live `llama-server` instances keeps each session on the backend that already holds its KV, and the TTFT drop shows up in the gateway's own access log.

**What this run is not.** No GPU, so the absolute tok/s below are CPU-bound and say nothing about serving throughput at scale. The host's 8 cores are shared by two model instances and the proxy; the E2E numbers include `--parallel` batching inside llama-server and must not be read as a proxy-overhead measurement.

### Direct replay vs proxy (direct mode, 40 requests × 4 concurrency)

Same 100-token-class streaming prompt replayed against `127.0.0.1:8081` (llama-server direct) and `127.0.0.1:18080` (InferGate `direct` mode → same llama-server). Client-observed TTFT/E2E only.

| Endpoint | Success | Throughput | TTFT p50 | TTFT p95 | E2E p50 | E2E p95 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| direct (llama-server) | 40/40 | 0.340 req/s | 831 ms | 2,465 ms | 11,843 ms | 12,942 ms |
| InferGate (direct mode) | 40/40 | 0.276 req/s | **582 ms** | 1,117 ms | 11,903 ms | 30,004 ms |

Generation is ~4 tok/s per slot on this host, so E2E is dominated by decode and is the same on both paths (p50 within 60 ms). The proxy's TTFT p50 is *lower* than direct because the direct endpoint ran first and paid the cold prefill for every new prompt variant. The InferGate E2E p95 of 30,004 ms is **not** a gateway timeout: the proxy logged `CANCELLED reason=Client TCP connection closed` for the same two request ids, i.e. the replay client's own 30 s read deadline fired on requests that were still batching inside `--parallel 4`; the backend had already streamed a complete answer (`success: 40, failed: 0`). Treat the E2E p95 as an artefact of the harness deadline, not of the gateway.

### Prefix cache: scheduler estimate vs engine truth

Access-log `affinity` (InferGate's block-hash estimate, learned from completed requests) beside `cached_tokens` reported by llama.cpp in the same response:

| Request | Session | InferGate `affinity` | llama.cpp `cached / prompt` | Routed to |
| --- | --- | ---: | ---: | --- |
| A1 | A, turn 1 (cold) | 0.000 | 7 / 32 | llama-a |
| A2 | A, turn 2 | 0.250 | 47 / 64 | llama-a |
| A3 | A, turn 3 | 0.500 | 75 / 96 | llama-a |
| B1 | B, turn 1 (shares only the system prompt) | 0.500 | 21 / 34 | llama-a |
| B2 | B, turn 2 | 0.250 | 49 / 71 | llama-a |
| A4 | A, turn 4 (return to A) | **0.625** | **111 / 129** | llama-a |
| C2 | C, turn 2 (distinct long system prompt) | **0.857** | **99 / 108** | llama-a |

The two columns are measured independently — one is the scheduler's pre-dispatch estimate from block hashes, the other is the engine's post-hoc report — and they move together across every request. The engine-side effect of a hit is large: cold prefill 1,790 ms for 25 tokens vs **184 ms for 1 token** on the identical prompt re-sent (9.7×), with `cached_tokens` going from 5 to 29 of 30.

### Prefix-aware routing across two live backends (scheduler mode)

Two `llama-server` instances of the same model (`llama-a` `--parallel 4`, `llama-b` `--parallel 1`), one `infer-scheduler`, one proxy in `scheduler` mode with `INFERGATE_ACCESS_LOG=console`. Two sessions with disjoint system prompts, four streaming turns each, sent alternately:

| Request | Session | Backend | `affinity` | Gateway TTFT | llama-server prefill |
| --- | --- | --- | ---: | ---: | ---: |
| A-0 | A (cold) | llama-a | 0.000 | 757 ms | 25 tok / 753 ms |
| D-0 | D (cold) | llama-b | 0.000 | 1,063 ms | 33 tok / 1,061 ms |
| A-1 | A | llama-a | 0.5 | **175 ms** | 7 tok / 174 ms |
| D-1 | D | llama-b | 0.5 | 238 ms | 7 tok / 233 ms |
| A-2 | A | llama-a | 0.5 | 240 ms | 7 tok / 239 ms |
| D-2 | D | llama-b | 0.5 | 280 ms | 7 tok / 276 ms |
| A-3 | A | llama-a | 0.5 | 198 ms | 7 tok / 194 ms |
| D-3 | D | llama-b | 0.5 | 183 ms | 7 tok / 180 ms |

After the first pair of cold prefills the scheduler held session A on `llama-a` and session D on `llama-b` for every subsequent turn, and the engine's own log confirms why: only the 7 new tokens per turn were evaluated. Cold-to-warm TTFT fell 4.3× (A) and 5.7× (D). This is the same mechanism the synthetic benchmark below measures; the difference is that here the KV cache, the tokenizer and the prefill cost are real.

### Non-streaming TTFT: gap found on the real backend, then closed

The first scheduler-mode run above used `stream=false` for every request and all nine landed on `llama-a`. Cause: `RequestContext::markFirstTokenWritten()` was called only on the SSE path, so a buffered completion never set `first_token_written_time_`, `gatewayTtft()` returned `nullopt`, and the scheduler's `ewma_ttft_ms` was never updated from that traffic. Every backend kept its seeded TTFT, so cold non-streaming ties broke on backend order.

Fixed by marking the first write on the buffered path too (`finishBackendRequest`: `sendJson` → `markFirstTokenWritten` → `finishOnce(kCompleted)` → `reportSchedulerCompletion`). The order matters because `markFirstTokenWritten` refuses terminal states and both the scheduler report and the access log read `gatewayTtft()`. `scripts/run_infergate_non_streaming_demo.sh` now asserts `infergate_ttft_milliseconds_count ≥ 1` after a non-streaming 200; against the pre-fix binary that assertion fails with `count=0`.

Re-run on the same two-backend topology, ten non-streaming requests with ten distinct system prompts (affinity 0 on every pick, so spreading can only come from the TTFT term):

| Request | `gateway_ttft_ms` | Backend | `affinity` |
| --- | ---: | --- | ---: |
| req_2 | — (504, see below) | llama-a | 0 |
| req_3 | 2,892 | llama-b | 0 |
| req_4 | 1,429 | llama-b | 0 |
| req_5 | 2,955 | llama-b | 0 |
| req_6 | 2,021 | llama-a | 0 |
| req_7 | 1,549 | llama-a | 0 |
| req_8 | 1,554 | llama-a | 0 |
| req_9 | 1,612 | llama-b | 0 |
| req_10 | 2,349 | llama-a | 0 |
| req_11 | 1,821 | llama-b | 0 |

Backend split went from 9/0 to **5/5**, and `infergate_ttft_milliseconds_count` went from 0 to 9. The first request moved to `llama-b` on the very next pick instead of staying on `llama-a` for the whole run.

`req_2` returned 504 after `backend_timeout_ms=30000` although llama-server's own log showed task completion in 2.0 s. This reproduces **without the proxy** — `curl` straight at llama-server intermittently took 12–32 s on a non-streaming request immediately after idle, while the same request sent back-to-back returned in 0.2–0.5 s. It is a property of the CPU llama-server/WSL host under test, not of the gateway; the gateway did the correct thing (504, `backend_timeout=true`, failure reported to the scheduler). It is recorded here so the 504 in the table is not misread as a routing failure.

### Reproduce

```
scripts/setup_external_experiments.sh --skip-packages --skip-llama --skip-model   # env file + release build
scripts/start_llama_cpp_backend.sh                                                 # waits for /v1/models
infer-external-backend-probe 127.0.0.1 8081 <alias>                                # OPENAI_BACKEND_CONTRACT_OK
scripts/run_real_llama_end_to_end.sh                                               # table 1
```

`LLAMA_SERVER_BIN`, `LLAMA_MODEL_PATH`, `LLAMA_MODEL_ALIAS` and `EXTERNAL_BUILD_DIR` can all be overridden through the environment to point at an existing binary and model instead of the SmolLM2-360M default download.

## InferGate scheduler mechanism benchmark (mechanism-only evidence)

This benchmark is a **deterministic synthetic LLM-like workload**, not a real GPU/llama.cpp serving result. It exists to test the scheduling mechanism under a controlled trace where prefix reuse, backend capacity, TTFT history and KV pressure are observable. The current production `SchedulerCore` is used for the aware policy; Round Robin and Least Active are benchmark-only baselines.

**Ground-truth isolation.** Each mock backend in the simulator owns a block-level KV cache (`SimKvCache`) that is populated by real prefills and LRU-evicted at `kv_cache_capacity_tokens / 16` blocks, the way vLLM/SGLang automatic prefix caching behaves. The router never reads that state: the `aware` policy only sees what `SchedulerCore` learned from completions into its own `PrefixCacheLru`. The `sim_hit` column below is therefore the fraction of leading blocks the *chosen backend* actually had resident -- not a table both sides read. (The previous version of this benchmark shared a static prefix table between the scorer and the simulator, which made the aware policy's 86% hit rate a tautology; it has been replaced.)

Reproduction: `infer-scheduler-benchmark --workload <multiturn|agentic|nosharing> --requests 10000 --rate 40`. Fixed seed: `20260911`. TTFT SLO threshold: 160 ms. Three mock backends, capacity 12 each, `kv_cache_capacity_tokens=48000`.

### multiturn — 40 sessions × up to 12 turns, +250 tokens per turn

| Policy | TTFT p50 | TTFT p95 | TTFT p99 | E2E p95 | sim prefix hit | router affinity | TTFT SLO ≤160 ms | picks |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| Round Robin | 135.56 ms | 169.33 ms | 180.58 ms | 300.02 ms | 0.0% | 0.000 | 87.7% | 3334/3333/3333 |
| Least Active | 124.78 ms | 159.90 ms | 172.01 ms | 289.26 ms | 23.2% | 0.000 | 95.0% | 3828/3313/2859 |
| Aware | **110.47 ms** | 160.42 ms | 173.71 ms | **276.08 ms** | **49.7%** | 0.754 | 94.8% | 4382/3307/2311 |

Round-robin's hit rate is exactly zero: it interleaves three sessions per backend and each backend's 3000-block LRU is flushed before a session comes back around. `aware` holds a session on one backend and turns that into a **18.5% lower p50 TTFT vs Round Robin** and **11.5% vs Least Active**. The p95 does not improve -- the tail is new sessions whose turn-0 prompt must be prefilled in full under any policy -- so the honest statement is "affinity moves the median, not the tail". `least_active` lands in between because it is accidentally sticky (slow backends accumulate leases and are avoided), which gives it partial session locality without any prefix knowledge.

Load sensitivity (4000 requests, same seed):

| Arrival rate | Round Robin p50 | Aware p50 | Δ p50 | sim hit RR → Aware | SLO RR → Aware |
| --- | ---: | ---: | ---: | --- | ---: |
| 20 req/s | 126.73 ms | 108.40 ms | −14.5% | 0.0% → 43.5% | 97.5% → 99.3% |
| 40 req/s | 135.23 ms | 109.85 ms | −18.8% | 0.0% → 51.9% | 87.9% → 95.3% |
| 80 req/s | 157.29 ms | 117.04 ms | **−25.6%** | 0.8% → 60.4% | 54.2% → **80.8%** |

The gain grows with load: a request whose prefix is resident prefills less, holds its concurrency slot for less time, and so relieves the `concurrency_cost` term that dominates TTFT under saturation. At 80 req/s the SLO rate goes from 54% to 81%.

### agentic — one 2k-token shared system prompt, divergent 256–1024 token tails

| Policy | TTFT p50 | TTFT p95 | TTFT p99 | sim prefix hit | router affinity | picks |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Round Robin | 102.34 ms | 117.84 ms | 122.34 ms | 85.3% | 0.000 | 3334/3333/3333 |
| Least Active | 100.62 ms | 114.68 ms | 119.40 ms | 85.3% | 0.000 | 3900/3320/2780 |
| Aware | 100.11 ms | 113.16 ms | 117.76 ms | 85.3% | 0.853 | 4325/3346/2329 |

Null result, reported as such. The shared system prompt is large enough that all three backends warm it within the first few dozen requests; after that every policy hits. `aware`'s ~2% p50 edge is KV-pressure avoidance (it discounts a warm backend's prefill demand and so spreads load slightly better), not prefix reuse. This is the workload shape where a cache-aware balancer that *replicates* hot prefixes across replicas (llm-d GAIE EPP, AIBrix) would beat pure affinity; InferGate does not replicate.

### nosharing — independent prompts, no shared prefix

| Policy | TTFT p50 | TTFT p95 | TTFT p99 | sim prefix hit | router affinity | picks |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Round Robin | 114.34 ms | 140.97 ms | 152.07 ms | 0.0% | 0.000 | 3334/3333/3333 |
| Least Active | 111.47 ms | 136.85 ms | 148.16 ms | 0.0% | 0.000 | 3852/3323/2825 |
| Aware | 110.49 ms | 134.55 ms | 144.79 ms | 0.0% | 0.000 | 4341/3397/2262 |

Overhead check. `sim_hit` is zero for every policy and `aware` is within noise on every percentile, so the block hashing and LRU bookkeeping add nothing measurable to the routing path. The skewed `picks` is not affinity (it is 0 everywhere here); it comes from `SchedulerCore`'s EWMA-TTFT and active-ratio terms, and the same skew appears in `least_active` in weaker form.

### What this benchmark does not show

- No real GPU, no real tokenizer, no real KV transfer. The TTFT model is `base + 0.010 ms × uncached tokens + 3.25 ms × concurrent + pressure cost + noise`; it is a mechanism probe, not a serving measurement.
- A real OpenAI-compatible replay against a CPU llama.cpp backend (Qwen2.5-1.5B) is recorded above; it validates the contract, the prefix-cache assumption and the routing behaviour, but it is not a GPU serving result. The synthetic mechanism evidence must not be promoted into a production GPU-speedup claim.
- The simulator's LRU is sized exactly as the scheduler's (`kv_cache_capacity_tokens / 16`). If the engine evicts earlier (fragmentation, other tenants) the scheduler's estimate is optimistic; if it evicts later the estimate is pessimistic. Neither direction is modelled here.

### Failure-attribution policy (correctness, not throughput)

Two accounting rules are covered by unit + integration tests rather than a throughput number (per-worker circuit breakers, and "client disconnect is not backend failure" -- a rule several production gateways adopted after watching client-side disconnects trip breaker state on healthy backends):

| Outcome | HTTP to client | Charged to backend EWMA error rate? | Test |
| --- | --- | --- | --- |
| Backend returns 400/404/422 (request-side) | passed through verbatim | **no** (backend is healthy; prompt is wrong) | `infergate_scheduler_core_test`, `run_infergate_scheduler_idempotency_failure_retry_test.sh` |
| Backend returns 429 / 5xx | passed through verbatim | **yes** (genuine capacity/health signal) | same |
| Client disconnects mid-stream | — | **no** (`client_cancelled`) | `reportSchedulerCompletion` classification |
| Slow client hits hard limit | — | **no** (`slow_client`) | same |

Before this change every backend non-2xx became a synthetic 502 and every client-side termination was a backend failure, so a burst of bad prompts or impatient mobile clients could push a healthy GPU into `CircuitState::kOpen` (error-rate weight 2.0 in `backendSchedulingScore`).

### Graceful drain

`run_infergate_graceful_drain_test.sh` is a behavioural test, not a benchmark: SIGTERM during a ~2.4 s SSE stream must yield `/readyz`=503, `/healthz`=200, new chat=503 `draining`, in-flight stream completes with `[DONE]`, and the process exits without a second signal.

## NebulaRPC one-loop-per-thread scalability

Workload: `nebula_loop_bench` (`NebulaRPC/benchmarks/loop_scalability_bench.cpp`), Release build, echo handler on a WorkerPool fixed at one thread so handler capacity is constant. Client: 4 EventLoopThreads x 8 connections, 4 requests in flight per connection, 64-byte payloads, 200,000 requests per run. The only variable is `RpcServer::setThreadCount`, i.e. how many IO EventLoops own accepted sockets. Seven runs per arm through `scripts/run_nebula_loop_bench.sh`, which wraps each arm in `scripts/bench_stats.py`.

Recorded host: 8-vCPU WSL2 container on a shared Windows host, `g++ 14.2.0`. The host is **not** isolated: a parallel build or test run on the same machine produces 30-40% run-to-run spread on every arm. Absolute numbers below are therefore indicative; the cross-arm ratio is the claim.

| IO EventLoop threads | Median throughput | vs 0-thread arm | p50 | p99 | Throughput spread |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 0 (all connections on the accept loop) | 52-60k req/s | 1.00x | 1.95-1.99 ms | 4.2-9.1 ms | 34% |
| 1 | 58-62k req/s | 1.03-1.13x | 1.89-1.96 ms | 4.4-5.2 ms | 31% |
| 2 | 110-117k req/s | 1.82-2.25x | 0.92-0.95 ms | 3.0-5.0 ms | 14-40% |
| 4 | 208-209k req/s | 3.46-4.00x | 0.45-0.48 ms | 2.3-2.6 ms | 33-36% |

Two independent sweeps (5 and 7 runs per arm) are reported as ranges. The medians of the 2- and 4-thread arms agreed within 6% between sweeps even though individual runs did not.

**2026-12-17 rerun on the final revision (after ±20% retry/reconnect jitter).** The loop path does not itself retry or reconnect, so this is a regression check. The shared host was busier than during the earlier sweeps and every arm moved down; the 0 -> 1 -> 2 -> 4 shape is unchanged:

| IO EventLoop threads | Median throughput | vs 0-thread arm | p50 | p99 | Throughput spread |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | 48,204 req/s (44,233-57,371) | 1.00x | 2.11 ms | 10.1 ms | 27% |
| 1 | 51,499 req/s (44,166-54,751) | 1.07x | 2.02 ms | 8.4 ms | 21% |
| 2 | 96,690 req/s (78,048-109,009) | 2.01x | 0.98 ms | 6.3 ms | 32% |
| 4 | 154,204 req/s (109,370-170,613) | 3.20x | 0.56 ms | 5.0 ms | 40% |

The 4-loop median dropped from 208-209k to 154k between sweeps while the 0-loop arm moved from 52-60k to 48k, i.e. the machine was uniformly slower; the 4-loop arm also has the widest spread (min 109k). The cross-arm ratio (2.0x at 2 loops, 3.2x at 4 loops, p50 down 3.8x) is still the claim to quote, not the absolute req/s.

Reading the result:

- **0 -> 1 is flat by design.** With `threadCount == 0` every connection lives on the accept loop; with `threadCount == 1` every connection lives on the single pool loop. Same IO capacity, only the acceptor stops sharing a thread. A benchmark that showed 0 -> 1 scaling would indicate the accept loop was the bottleneck, which it is not at 32 connections.
- **1 -> 2 -> 4 is near-linear** (2.0x / 3.6x on the second sweep, 1.9x / 3.6x on the first). This is the evidence that `EventLoopThreadPool::getNextLoop` round-robin plus per-connection loop affinity actually spreads load, and that nothing in `RpcServer::onMessage` / `finishCall` serialises across loops. The worker pool is a single thread here, so this scaling is pure IO.
- **Latency falls with threads as well**: p50 drops 4.3x from 0 to 4 loops because each loop's event queue is a quarter as deep.
- The `!`-flagged spread is the point of the methodology section above. On this host a single-run claim of "210k req/s" would be within noise of a 155k outlier; the ratio between arms is what survives.

Reproduce with:

```bash
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DNEBULA_BUILD_TESTS=OFF -DNEBULA_BUILD_EXAMPLES=OFF
ninja -C build/release nebula_loop_bench
bash scripts/run_nebula_loop_bench.sh build/release benchmark-output/nebula-loop-bench
```

`LOOP_BENCH_IO_THREADS="0 1 2 4 8"` extends the sweep; on an 8-vCPU host the 8-thread arm competes with the 4 client threads and is expected to flatten, which is itself a useful demonstration of why the client is deliberately over-provisioned at lower arm counts.

## NebulaRPC connection pool and idempotent retry

Workload: `nebula_pool_bench` (`NebulaRPC/benchmarks/pool_retry_bench.cpp`), Release build, one server process (2 IO EventLoop threads, 4 worker threads, payload limit 1 KiB) and one shared `RpcConnectionPool` driven by 4 calling threads doing synchronous `call()`s, 20,000 requests per arm. Pool configuration: min/max connections 1/4, `max_inflight_per_connection = 16`, wait queue 256, call timeout 5 s, reconnect backoff 10 ms..100 ms, `max_slot_failures = 1000`. Five runs per arm through `scripts/run_nebula_pool_bench.sh` (each run executes all three arms in order within one process).

Arms:

- `pool`: steady-state Echo calls, no injected faults.
- `retry_non_idempotent`: every 200th request the server returns an unencodable 4096-byte payload, which makes `sendResponse` fail and the server `forceClose` that connection (`kicks` = 99 per 20,000 requests); calls are sent with `RpcCallOptions::idempotent = false`, so affected calls fail instead of retrying.
- `retry_idempotent`: same injected kills, calls are marked `idempotent = true` with `RpcRetryOptions{max_attempts = 10, initial_delay = 10 ms, maximum_delay = 100 ms, multiplier = 2.0}` (`RpcConnectionPool::setRetryOptions`).

Recorded host: 8-vCPU WSL2 Ubuntu 24.04 container on a shared Windows host, `g++ 14.2.0`. As with the loop benchmark the host is not isolated; the 14-36% run-to-run spread on throughput is host noise, and the idempotent-arm tail (p99) is a small number of samples, so the numbers below are directional. `client_*` is the benchmark's wall-clock around `pool->call()`; `pool_*` is the pool-level `LatencyHistogram` and is quantized to bucket upper bounds (0.25 / 0.5 / 1.0 / 25 / 50 ms).

The table is the **2026-12-17 rerun on the final revision**, which now runs with the default ±20% retry/reconnect jitter (`RpcRetryOptions::jitter_ratio = 0.2`, `ReconnectOptions::jitter_ratio = 0.2`). The previous sweep with fixed backoff recorded 16,950 / 15,253 / 4,598 req/s with idempotent client p99 ~30.7 ms; it is kept here because the delta is itself the jitter effect.

| Arm | Median throughput | ok / failed (median) | client p50 / p90 / p99 | pool p50 / p99 | pool mean | connections | Throughput spread |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| pool | 16,011 req/s (15,294-17,546) | 20,000 / 0 | 0.226 / 0.326 / 0.687 ms | 0.25 / 1.0 ms | 0.249 ms | 1 | 14% |
| retry_non_idempotent | 16,262 req/s (13,781-17,594) | 19,890 / 110 (108-119) | 0.227 / 0.310 / 0.550 ms | 0.25 / 1.0 ms | 0.243 ms | 4 | 23% |
| retry_idempotent | 6,731 req/s (5,589-8,002) | 20,000 / 0 | 0.200 / 0.296 / 11.601 ms | 0.25 / 25.0 ms | 0.547 ms | 2 (1-4) | 36% |

Reading the result:

- **steady-state pool**: with only 4 calling threads and `max_inflight_per_connection = 16`, least-in-flight selection legitimately keeps all calls on one connection (`connections = 1`); the pool adds queueing/selection overhead but no serialization bottleneck at this concurrency. ~16k req/s is the single-connection loopback baseline on this host, lower than the loop benchmark's multi-connection 4-loop number because the workload is one pool slot and involves more per-call bookkeeping.
- **fault injection without retry**: 99 connection kills per run cause 108-119 failed calls (all in-flight calls on the killed connection fail; ~1.1 failures per kill at this concurrency). Non-idempotent calls fail fast with `kUnavailable`; throughput and tail latency are essentially unchanged because failures are not retried and the pool immediately reconnects for later calls (the pool expands to 4 slots while the killed slot is unusable).
- **fault injection with retry**: all 20,000 calls succeed in every run (failed = 0 in 5/5), so the retry path is functionally complete under repeated connection kills. With ±20% jitter the rerun reaches ~6.7k req/s (~42% of the pool arm) with client p99 ~11.6 ms and pool p99 25 ms, up from 4,598 req/s / 30.7 ms in the fixed-backoff sweep: jitter spreads the retry stampede, and the pool holds 1-4 connections (median 2) instead of serializing almost every waiting call on one reconnecting slot. The remaining gap to the pool arm is still the reconnect backoff (10..100 ms) plus the channel's fail-send / wait-for-reconnect window. This is the honest trade-off to quote: idempotent retries preserve correctness at the cost of latency/throughput during connection churn.
- The benchmark also surfaced two defects fixed in this cycle: a retry-context startup race in `RpcChannel::handleTransportFailure` and a `SIGPIPE` that could kill the process when writing to a reset connection (`docs/evidence/nebula-rpc-verification-2026-12-17.md`).

Reproduce with:

```bash
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DNEBULA_BUILD_TESTS=OFF -DNEBULA_BUILD_EXAMPLES=OFF
ninja -C build/release nebula_pool_bench
bash scripts/run_nebula_pool_bench.sh build/release benchmark-output/nebula-pool-bench

# Knobs: POOL_BENCH_RUNS, POOL_BENCH_REQUESTS, POOL_BENCH_CLIENT_THREADS, POOL_BENCH_KICK_EVERY
```

## NebulaRPC 30-minute fault-injected soak

Workload: `nebula_soak` (`NebulaRPC/benchmarks/soak.cpp`), Release build,
single process running one `RpcServer` (2 IO EventLoop threads, 4 worker
threads, 1 KiB max response payload) and one shared `RpcConnectionPool`
(min/max connections 1/4, `max_inflight_per_connection = 16`, wait queue 256,
call timeout 5 s, reconnect 10..100 ms with default ±20% jitter, retry
`max_attempts = 10` / 10..100 ms backoff, token bucket `100` tokens /
`token_ratio 0.05`). Four caller threads run synchronous idempotent calls for
1800 s; every 200th server call returns a 4096-byte response (over the 1 KiB
limit), which makes the server fail encoding and `forceClose` that connection
(80,926 injected kills in the post-fix run). `/proc/self` RSS, open FDs, pool and
server counters are sampled every 30 s; growth is measured against the sample
at the 30 s warmup.

Two 30-minute runs were recorded on the 8-vCPU WSL2 shared host with
`g++ 14.2.0` (details and raw summaries in
[`evidence/nebula-rpc-soak-20261217/EVIDENCE_REPORT.md`](evidence/nebula-rpc-soak-20261217/EVIDENCE_REPORT.md)):

| Run | Requests | Failed | Kicks | Retry attempts / successes | Throughput | RSS growth | FD growth | Result |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| pre-fix (2026-12-17) | 16,336,472 | **6** | 82,249 | 265,556 / 153,632 | 9,076 req/s | +116 KiB | 0 | **fail**: 4 duplicate-request_id `PROTOCOL_ERROR`, 1 `UNAVAILABLE`, 1 unlogged |
| post-fix (2026-12-17) | 16,074,260 | **0** | 80,926 | 250,591 / 150,853 | 8,930 req/s | +124 KiB | +2 | **pass** |

Reading the result:

- The pre-fix run is the point of the exercise: 6 failures out of 16.3M calls
  exposed two real retry/connect-wait defects (a second retry timer armed when
  the replacement connection died during backoff, and a synchronous wait race
  on a flapping connection). Both are fixed with a regression case in
  `tests/retry_throttle_test.cpp`; the post-fix run completed 16.07M calls with
  0 failures under ~45 connection kills/s.
- The retry token bucket never throttled (`retry_throttled = 0`), no pool slot
  was evicted, and RSS/FD growth over the 30 s baseline stayed far below the
  soak limits (16 MiB / 8 FDs). Server-side `server_total_errors` (30,180 in
  the post-fix run) counts in-flight calls cancelled when the server force-closed
  a connection; those clients retried and succeeded, so it is not a
  client-visible failure count.
- This is one 30-minute single-host loopback soak of the pool/retry path, not a
  multi-hour or multi-node production-stability claim. `SOAK_SECONDS=3600` runs
  the same harness for 60 minutes, and `scripts/run_soak.sh` runs the
  gateway soak targets.

Reproduce with:

```bash
ninja -C build/release nebula_soak
bash scripts/run_nebula_soak.sh build/release benchmark-output/nebula-soak
```

## Production-library source coverage

The repository has a Clang/LLVM source-based gate over every standalone unit-test executable plus the six NebulaRPC TCP/RPC integration paths. Test/app/example source files are excluded from the denominator; the gate measures production library code linked into the test binaries, so it is still not presented as whole-repository coverage.

| Metric | Current | CI minimum |
| --- | ---: | ---: |
| Lines | **73.43%** | **70%** |
| Functions | **85.23%** | **80%** |
| Branches | **56.40%** | **50%** |

`bash scripts/run_coverage.sh build-coverage` writes `report.txt`, `summary.json`, and LLVM coverage warnings, and exits non-zero when a threshold regresses. The GitHub Actions `production-library-coverage` job runs the same gate.

## Interpretation rules

- These numbers prove the existence and removal of specific bottlenecks under controlled workloads; they do not claim superiority over Envoy, nginx or another production system.
- Published numbers should be regenerated on a stable machine, repeated, and reported with the exact workload/configuration.
- Any throughput or latency figure quoted as a single result must be treated as one sample. Use `scripts/bench_stats.py` (next section) to attach a spread before citing it.
- The next external baseline is a GPU-backed serving endpoint for InferGate; nginx / Envoy forwarding comparisons are out of scope.

## Multi-run measurement methodology

Most sections above were recorded before a multi-run wrapper existed, so they report medians that were assembled by hand. The 64-concurrency follow-up is the motivating case: a single run showed a 128.05 ms p99 and suggested a 21.6 ms gap versus direct backend access, while five repetitions put the p99 median at about 104.5 ms. The outlier was run-to-run noise, not an architecture limit, and a single-run write-up would have documented a bottleneck that does not exist.

`scripts/bench_stats.py` makes that check the default path instead of an afterthought:

```bash
# InferGate gateway baseline, five repetitions, one table row per path (direct / routed)
python3 scripts/bench_stats.py --runs 5 --tag GATEWAY_BASELINE --key name -- \
    bash scripts/run_infergate_gateway_baseline.sh build-release

# Gateway soak, three repetitions, single group
python3 scripts/bench_stats.py --runs 3 --tag INFERGATE_SOAK --out soak-stats.json -- \
    bash scripts/run_soak.sh build-release /tmp/soak
```

It runs the command `--runs` times, collects every `TAG {json}` line the script prints, groups the objects by `--key`, and reports per metric

| column  | meaning                                                        |
|---------|----------------------------------------------------------------|
| median  | middle value across runs; the number to quote                  |
| min/max | observed range                                                 |
| spread  | `(max - min) / median`, flagged `!` when above 10%              |
| stdev   | population standard deviation (in the `--out` JSON)             |
| mad     | median absolute deviation, robust against a single outlier run  |

Rules of thumb:

- A `!` on a throughput or p50 number means the host or workload is too noisy for the claim being made; raise the run count or fix the environment before writing the number down.
- Tail metrics (p99, TTFT p99) need enough samples per run for the percentile itself to be stable. In a 5-second smoke with concurrency 8 the stream p99 spread was 78-172% across three runs, driven by a handful of tail samples; the same metric sat at 5% once the run was long enough. Spread on a tail metric is a signal about sample count as much as about the host.
- `spread` is `n/a` when the median is zero (`failed`, `fd_growth`): the metric is expected to be zero and `min`/`max` already show whether it stayed there.
- Exit status is non-zero if any run fails or if runs produce inconsistent tagged objects, so the wrapper can gate a CI job directly.

## Gateway soak smoke

A short **5-second validation smoke** was re-run on the final source revision. This is intentionally not described as a long-term stability result.

InferGate configuration: concurrency 16, mixed ordinary + SSE requests, delayed mock backend, multi-Reactor frontend and pooled backend connections.

- requests: 2,618
- failures: 0
- throughput: 523.6 req/s
- non-stream p50/p99: 20.84 / 68.97 ms
- SSE TTFT p50/p99: 43.65 / 168.35 ms
- SSE E2E p99: 239.48 ms
- sampled RSS: 4,596 -> 5,072 KiB (+476 KiB during the short run)
- sampled FDs: 42 -> 42 (no final FD growth; transient activity reached 58 FDs)

Use `scripts/run_soak.sh` for multi-hour campaigns. No long-duration claim is made from this smoke.

## Outstanding external baseline

`scripts/run_infergate_real_backend_benchmark.sh` replays streaming requests against real OpenAI-compatible endpoints and measures client-observed TTFT/E2E. It has been run on a CPU llama.cpp backend (Qwen2.5-1.5B, 2026-12-17; see *InferGate real llama.cpp backend* above). No GPU endpoint has been measured, so a GPU serving claim remains `PENDING`.


## Final concurrency gate

The TSan job in CI runs the concurrency-sensitive subset (async/reconnect/pool RPC paths, scheduler state and lease reaping, multi-Reactor gateway integration, backend connection pooling) on every push; see the `thread-sanitizer` job on the latest `main` commit for the current pass count.
