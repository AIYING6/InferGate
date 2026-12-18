# InferGate

A C++20 OpenAI-compatible LLM inference gateway on top of **NebulaRPC**, a from-scratch epoll Reactor / RPC runtime that ships in the same tree. InferGate sits between clients and OpenAI-compatible model backends (vLLM, llama.cpp, SGLang, TGI) and does the three things a naive reverse proxy does not: **route each request to the backend that already holds the most of its KV prefix**, stay correct under backend failure and client cancellation, and expose every one of those decisions as a metric.

```text
Client
  |
  v
InferGate Proxy ---------------------> Redis (optional shared state)
  |      |
  |      +---- control RPC ----> InferScheduler
  |                                |
  +---- HTTP/1.1 backend lanes -----+----> OpenAI-compatible model backends

NebulaRPC: Buffer/Socket -> Channel -> EventLoop/epoll -> TCP -> RPC
```

## 30-second review path

1. Read the measured bottlenecks in **Engineering highlights** below.
2. Open [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) for the data/control-plane diagrams.
3. Open [`docs/CODE_TOUR.md`](docs/CODE_TOUR.md) for the shortest path through the hot code.
4. Read [`docs/ENGINEERING_WALKTHROUGH.md`](docs/ENGINEERING_WALKTHROUGH.md) for problem -> diagnosis -> mechanism -> trade-off stories.
5. Check [`docs/BENCHMARK_RESULTS.md`](docs/BENCHMARK_RESULTS.md) and [`docs/LIMITATIONS.md`](docs/LIMITATIONS.md) for evidence and claim boundaries.

## Engineering highlights

| Area | Implementation / measured result |
| --- | --- |
| Prefix-cache-aware routing, real llama.cpp | Two live backends, scheduler mode: sessions held on their warm backend for every turn; cold→warm gateway TTFT **757→175 ms** and **1,063→183 ms** (Qwen2.5-1.5B Q4_K_M, CPU). Scheduler `affinity` agrees monotonically with the engine's own `cached_tokens` on every request |
| Backend HOL blocking | 1 → 4 backend HTTP lanes: **9.93 → 39.77 req/s**, p99 **1644 → 405 ms** on the recorded local workload |
| Redis on Reactor thread | Bounded blocking executor + persistent pool: **47.65 → 192.25 req/s**, connections **100 → 4** on the recorded local workload |
| Prefix routing in simulation | 3334-pick workload: aware policy **49.7%** simulated hit rate vs **0%** for round-robin at equal TTFT; `nosharing` control shows hashing + LRU bookkeeping costs nothing measurable |

These are repository-local before/after mechanism measurements, not claims about production GPU serving. Exact workloads and caveats are in [`docs/BENCHMARK_RESULTS.md`](docs/BENCHMARK_RESULTS.md). An external smoke snapshot (real llama.cpp, 60 s soak) is under [`docs/evidence/external-20260915-195319/EVIDENCE_REPORT.md`](docs/evidence/external-20260915-195319/EVIDENCE_REPORT.md); a 30-minute fault-injected NebulaRPC soak (16M calls, 80,926 injected connection kills, 0 failures) is under [`docs/evidence/nebula-rpc-soak-20261217/EVIDENCE_REPORT.md`](docs/evidence/nebula-rpc-soak-20261217/EVIDENCE_REPORT.md). InferGate multi-hour campaigns remain `PENDING`.

## Core implementation

### InferGate

- OpenAI-compatible `/v1/chat/completions`, buffered and SSE streaming paths;
- **prefix-cache-aware routing** in two modes. Estimated: the prompt is rendered into a chain of 64-byte blocks and hashed with FNV-1a (`openai::prefixCacheBlocks`); every backend keeps a `PrefixCacheLru` of the block chains it was routed, learned from successful completions, sized from its KV budget; a pick scores each backend by *contiguous* prefix affinity (the scan stops at the first missing block, so a cached block that is not reachable from the start of the prompt counts for nothing) and pays `(1 - 0.5 × affinity)` of the input's KV demand. Precise: `POST /admin/prefix/{forget,remember,clear}` → RPC `ForgetPrefixBlocks` / `RememberPrefixBlocks` / `ClearPrefixBlocks` push the LRU toward the engine's real block table in both directions plus a whole-backend reset, each answering `forgotten` / `remembered` / `remaining` so the caller can tell whether the estimate was actually wrong. `infer-kv-event-adapter` drives those three from a vLLM KV-event feed (dependency-free msgpack decoder, fixtures pinned against real `msgspec` bytes; the hash-domain boundary is in [`LIMITATIONS.md`](docs/LIMITATIONS.md));
- request-aware scheduler with capability filtering, renewable process-incarnation-scoped leases, bounded completion retry and periodic expiry cleanup;
- backend non-2xx passthrough (status + body) so clients can tell "model not found" from "gateway down"; request-side 4xx and client-side cancellations are not charged to backend health;
- graceful drain mirroring sgl-router `--shutdown-drain-secs`: SIGTERM → `/readyz` 503 + new requests 503 `draining`, in-flight streams finish, process self-exits;
- bounded slow-client backpressure and cancellation propagation;
- JWT HS256, local/Redis idempotency with split RUNNING-owner-lease / DONE-replay-cache TTLs, Redis fixed-window distributed rate limiting;
- `GET /healthz` (liveness), `GET /readyz` (readiness) and Prometheus-text `GET /metrics` including a prefix-affinity histogram cross-checked against the access log by the integration tests;
- JSONL telemetry and OTLP-compatible payload generation.

Usage, endpoints and the KV-event adapter are documented in [`InferGate/README.md`](InferGate/README.md).

### NebulaRPC

- epoll/eventfd/timerfd Reactor and TCP connection lifecycle;
- binary framed RPC, multiplexed pending calls, deadlines/cancellation;
- reconnect, connection pooling and snapshot-based service discovery;
- generated RPC-metadata schema constants from `rpc_metadata.proto`;
- single-consumer C++20 `Task<T>` for RPC composition (network readiness remains Reactor/callback driven).

The low-level networking design has explicit muduo lineage; see [`docs/PROJECT_PROVENANCE.md`](docs/PROJECT_PROVENANCE.md).

## Build and test

Requirements: Linux, Python 3, CMake >= 3.28, Ninja, a C++20 compiler, and OpenSSL development headers.

```bash
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DNEBULA_WARNINGS_AS_ERRORS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

One-command Linux/WSL review path (defaults to four build jobs to avoid memory spikes on small machines):

```bash
bash scripts/quickstart.sh
```

Override with `BUILD_DIR`, `BUILD_TYPE`, or `BUILD_JOBS` when needed.

For a pinned package-manager path, the repository also ships a `vcpkg.json` manifest for OpenSSL:

```bash
bash scripts/bootstrap_vcpkg.sh
export VCPKG_ROOT="$PWD/.external/vcpkg"
cmake --preset vcpkg-debug
cmake --build --preset vcpkg-debug
ctest --preset vcpkg-debug
```

CI covers GCC/Clang builds, ASan+UBSan, a targeted TSan concurrency suite, two libFuzzer smoke targets, clang-tidy across production translation units, production-library source coverage, a short mixed-workload soak and a scheduled long soak.

Source-tree claim/hygiene checks:

```bash
python3 scripts/verify_release_integrity.py
```

On Linux/WSL the hygiene gate also requires every `scripts/*.sh` file to carry
the POSIX executable bit. ZIP extraction onto Windows/NTFS does not preserve
that bit reliably. If this snapshot is imported into Git on Windows, run
`git add -A` followed by `python scripts/prepare_git_filemodes.py` before the
first commit; the helper records `100755` directly in Git's index so a later
Linux/CI checkout restores executable scripts.

## Reproduce the evidence

- [`docs/BENCHMARK_RESULTS.md`](docs/BENCHMARK_RESULTS.md) — recorded local results.
- [`docs/BENCHMARK_PLAN.md`](docs/BENCHMARK_PLAN.md) — matched-baseline rules and follow-up matrix.
- [`docs/REPRODUCIBILITY.md`](docs/REPRODUCIBILITY.md) — exact commands.
- [`docs/DESIGN.md`](docs/DESIGN.md) — design trade-offs and rejected alternatives.
- [`docs/LIMITATIONS.md`](docs/LIMITATIONS.md) — scope and claim boundaries.
- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) — GitHub-rendered architecture and lifecycle diagrams.
- [`docs/CODE_TOUR.md`](docs/CODE_TOUR.md) — 10-minute source navigation path.
- [`docs/ENGINEERING_WALKTHROUGH.md`](docs/ENGINEERING_WALKTHROUGH.md) — design and measurement walkthrough organized by problem.

## External services for local experiments

`deploy/docker-compose.yml` starts Redis and an OpenTelemetry Collector. A llama.cpp server is available behind the optional `llama` profile and requires a local model file.

```bash
docker compose -f deploy/docker-compose.yml up -d
```

See [`docs/EXTERNAL_EXPERIMENTS.md`](docs/EXTERNAL_EXPERIMENTS.md) for the external benchmark workflow.

## Provenance

This repository was split out of a three-project portfolio (InferGate + NebulaRPC + MiniKV, an LSM-tree storage engine). The two other projects are published separately: [AIYING6/My_Mini-RPC](https://github.com/AIYING6/My_Mini-RPC) (NebulaRPC) and [AIYING6/My_Mini-KV](https://github.com/AIYING6/My_Mini-KV). One evidence snapshot under `docs/evidence/` records a joint campaign that was run on all three projects before the split and is kept as historical evidence. Nothing under `InferGate/` or `NebulaRPC/` depends on MiniKV.
