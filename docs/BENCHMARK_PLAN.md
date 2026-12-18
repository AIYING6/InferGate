# Benchmark plan

No performance number should be quoted until it has a matched baseline and reproducible configuration.

## InferGate

External baseline now implemented via `scripts/run_infergate_gateway_baseline.sh`:

1. client -> mock backend (direct baseline)
2. client -> nginx -> mock backend
3. client -> InferGate -> mock backend

The repository records completed 0 ms and 100 ms / concurrency-16 runs in `docs/BENCHMARK_RESULTS.md`. The wider matrix below remains follow-up work rather than a completed claim.

Matrix:

- concurrency: 1, 4, 8, 16, 32, 64, 128
- backend latency: 0, 10, 50, 100, 500 ms
- response mode: buffered JSON / SSE
- backend pool size: 1, 4, 8
- Redis: off / enabled

Record: throughput, p50/p95/p99, errors, CPU, RSS and gateway queue time. Controlled before/after A/B measurements are sufficient for repository-local mechanism claims. When sampling-profiler access is available, retain `perf`/flamegraph output as supporting evidence rather than implying that such a profile already exists.

## Scheduler evidence boundary

The repository includes a deterministic synthetic scheduler mechanism benchmark (`infer-scheduler-benchmark`) for Round Robin / Least Active / Aware comparisons. It is intentionally **not** a substitute for a real llama.cpp or GPU serving campaign. Real-backend evidence now exists for CPU: a 2026-12-17 run against two live `llama-server` instances (Qwen2.5-1.5B) is recorded in `BENCHMARK_RESULTS.md`, covering the OpenAI contract, the estimate-vs-`cached_tokens` agreement, and session stickiness across two backends. `scripts/run_infergate_real_backend_benchmark.sh` replays deterministic streaming prompts against real OpenAI-compatible endpoints and reports client-observed TTFT/E2E; GPU/KV-cache/server-queue telemetry must still come from the serving backend, and a GPU campaign is still outstanding.

## Reliability campaign

`scripts/run_soak.sh` provides a common 60s/6h/24h harness across InferGate and NebulaRPC; `scripts/run_nebula_soak.sh` runs the NebulaRPC pool/retry soak on its own (30 min default). Short smoke output validates the harness only. A long-term reliability claim requires completing and retaining a multi-hour campaign on the target Linux/WSL host.

## Evidence bundle

After an external campaign, run `scripts/render_external_results.py <experiment-dir>` (the all-in-one suite does this automatically). The generated report summarizes environment metadata, real-serving client TTFT/E2E, and soak resource growth while preserving missing sections as `PENDING`.

The mixed soak samples RSS and file-descriptor counts for the InferGate proxy and the NebulaRPC soak process. InferGate retains explicit growth thresholds.
