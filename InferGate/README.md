# InferGate

InferGate is an OpenAI-compatible C++20 inference gateway built on NebulaRPC's event-driven networking stack.

## Data path

```text
client
  -> Proxy frontend EventLoop pool
  -> auth / request validation
  -> Redis preflight (offloaded to bounded blocking-I/O workers when enabled)
  -> optional InferScheduler
  -> BackendConnectionPool
  -> inference backend
  -> buffered JSON response or SSE stream
```

## Core implementation

- `POST /v1/chat/completions`, buffered and SSE streaming modes;
- backend non-2xx status passthrough: a backend 404/429/500 reaches the client with its real code and body (instead of being collapsed into a synthetic 502), so clients can tell "model not found" from "gateway cannot reach backend";
- slow-client high-water/hard-limit protection;
- client-disconnect cancellation and backend request deadlines;
- **client-side terminations are not charged to backend health**: `client_cancelled` / `slow_client` / request-side 4xx completions report a neutral result to the scheduler so a burst of impatient clients or bad prompts cannot push healthy GPUs into the circuit breaker;
- **graceful drain** (`/readyz` + SIGTERM, mirrors sgl-router `--shutdown-drain-secs`): after SIGTERM/SIGINT the proxy flips `GET /readyz` to 503, refuses new chat requests with `503 code=draining`, lets in-flight requests finish, and exits on its own once drained or after `INFERGATE_DRAIN_SECS` (default 30). `/healthz` stays 200 throughout so orchestrators do not restart the process mid-drain. A second signal exits immediately;
- per-endpoint HTTP/1.1 connection pool (default 4 connections) using a small shared backend-I/O EventLoop set plus least-loaded lane selection, so long SSE requests do not serialize an endpoint or require one thread per connection;
- scheduler/lease path with distinct remote-vs-local-fallback semantics, renewable leases, capability checks (including tools) and heuristic scoring;
- **learned prefix-cache-aware routing (estimated mode)**: the scheduler renders every prompt into a chain of 64-byte block hashes (block *i* depends on block *i-1*, so any edit invalidates everything after it) and keeps one LRU per backend sized from that backend's `kv_cache_capacity_tokens`. A completed request teaches its block chain to the backend that served it; the next request's *affinity* is the fraction of its leading blocks the backend already holds. Affinity feeds two places: a score bonus (`0.75 × affinity`) that pulls a multi-turn conversation back to the same backend, and a KV-pressure discount (`input × (1 − 0.5 × affinity)`) so a warm backend is not penalised for tokens it will not prefill. Failed or expired leases never teach the LRU. Hard context limits are **not** relaxed by an estimate -- only the legacy operator-declared `cached_prefixes` can unlock a request that is nominally too long;
- runtime backend telemetry updates for queue depth and externally supplied KV/prefix state;
- configurable frontend Reactor pool (`INFERGATE_FRONTEND_IO_THREADS`, default 2);
- JWT HS256 and non-streaming `Idempotency-Key` support with **split TTLs**: an in-flight RUNNING record is a short owner lease (`idempotency_running_ttl`, default 120s) so a crashed owner is quickly reclaimable, while a DONE record is a longer replay cache (`idempotency_ttl`, default 600s) so retries after a network blip still hit the cache. The same split is applied to the Redis Lua scripts;
- optional Redis-backed distributed rate limit/idempotency state;
- Redis commands run on a bounded blocking-I/O executor instead of the proxy Reactor thread;
- Redis persistent connection reuse plus a small connection pool and buffered RESP parsing;
- bounded asynchronous telemetry JSONL pipeline;
- OTLP/HTTP-compatible trace payload generation;
- generic broker `topic/key/value` record encoding.

## Boundaries

The scheduler currently uses approximations:

- input token estimate is not a production tokenizer (4 bytes ≈ 1 token);
- prefix affinity is **estimated**, not observed: the scheduler infers what a backend holds from what it routed there, it does not read the engine's block table. It cannot see evictions caused by other tenants on the same GPU, nor KV that arrived by a path other than this gateway. The correction path is wired end to end in both directions (`POST /admin/prefix/forget` and `POST /admin/prefix/remember` → RPC `ForgetPrefixBlocks` / `RememberPrefixBlocks` → `PrefixCacheLru::forget` / `remember`), and `infer-kv-event-adapter` feeds it from vLLM `BlockStored` / `BlockRemoved` events (see below). What is **not** solved is the hash domain: vLLM hashes `(parent_hash, token_ids)` with sha256, this gateway's estimated mode hashes 64-byte text blocks with FNV-1a, and the adapter compresses the former to the uint64 the LRU stores. Events therefore address LRU entries the estimated-mode router never creates unless the *request* side also fills `prefix_blocks` with the same compression of the same engine hashes -- which needs an upstream that knows the tokenizer. The adapter is exact on the event side; precise mode as a whole is exact only when both sides agree on the hash;
- scoring weights are heuristic, not fitted from production traces;
- KV pressure depends on supplied scheduler telemetry/state.

Telemetry boundaries:

- OTLP payload compatibility is tested, but there is no runtime OTLP exporter in the proxy;
- `BrokerRecordEncoder` creates a broker-friendly record contract, but there is no embedded Kafka producer in the runtime.

## Prefix-aware routing: what the simulator says

`infer-scheduler-benchmark` is a trace-driven load generator whose mock backends keep their own block-level KV cache (populated by real prefills, LRU-evicted at `kv_cache_capacity_tokens`). The router never sees that state -- the `aware` policy only sees what `SchedulerCore` learned from completions. A prefix hit in the numbers below therefore comes from where the request was *actually* routed, not from a table both sides read.

```text
./infer-scheduler-benchmark --workload multiturn --requests 10000 --rate 40
round_robin    ttft_p50=135.56 ttft_p95=169.33 ttft_p99=180.58 sim_hit= 0.0% router_aff=0.000 slo160=87.7% picks=3334/3333/3333
least_active   ttft_p50=124.78 ttft_p95=159.90 ttft_p99=172.01 sim_hit=23.2% router_aff=0.000 slo160=95.0% picks=3828/3313/2859
aware          ttft_p50=110.47 ttft_p95=160.42 ttft_p99=173.71 sim_hit=49.7% router_aff=0.754 slo160=94.8% picks=4382/3307/2311

./infer-scheduler-benchmark --workload agentic --requests 10000 --rate 40
round_robin    ttft_p50=102.34 ttft_p95=117.84 sim_hit=85.3% picks=3334/3333/3333
least_active   ttft_p50=100.62 ttft_p95=114.68 sim_hit=85.3% picks=3900/3320/2780
aware          ttft_p50=100.11 ttft_p95=113.16 sim_hit=85.3% picks=4325/3346/2329

./infer-scheduler-benchmark --workload nosharing --requests 10000 --rate 40
round_robin    ttft_p50=114.34 ttft_p95=140.97 sim_hit= 0.0% picks=3334/3333/3333
least_active   ttft_p50=111.47 ttft_p95=136.85 sim_hit= 0.0% picks=3852/3323/2825
aware          ttft_p50=110.49 ttft_p95=134.55 sim_hit= 0.0% picks=4341/3397/2262
```

How to read it:

- **multiturn** (40 sessions × up to 12 turns, each turn appends ~250 tokens to a ~1.5k-token history) is the case the feature is built for. Round-robin's hit rate is exactly zero because it interleaves three sessions per backend and each backend's 3000-block LRU is flushed before a session returns. `aware` keeps a session on one backend and converts that into a **18% lower p50 TTFT** and a 50% real prefix-hit rate. The p95 does **not** improve: the tail is new sessions (turn 0) that must prefill in full whatever the policy, so affinity shifts the median, not the worst case;
- **agentic** (one 2k-token shared system prompt, divergent 256–1024 token tails) is the honest null result: once all three backends have warmed the shared prefix there is nothing left to win. The ~2% p50 edge is KV-pressure avoidance, not prefix reuse. This is the workload where a *cache-aware balancer that also replicates* (llm-d's GAIE EPP) would do better than pure affinity;
- **nosharing** (independent prompts) is the overhead check: `sim_hit` is zero for every policy and `aware` is within noise on TTFT, so hashing + LRU bookkeeping cost nothing measurable on the routing path. Its slightly skewed `picks` comes from the EWMA-TTFT and active-ratio terms in `SchedulerCore`, not from affinity -- affinity is 0 everywhere here.

The simulator is synthetic and deterministic; it is not a GPU benchmark. What it establishes is the *direction* and the *mechanism* (learned affinity → sticky sessions → real KV reuse), not an absolute speed-up. `--jsonl PATH` emits one record per request per policy for offline analysis; `--seed` makes runs reproducible.

## Proxy arguments

```text
infergate-proxy [proxy_port] [backend_host] [backend_port]
                [stream_high_water] [stream_hard_limit]
                [direct|scheduler] [jwt_secret|-]
                [local|redis] [redis_host] [redis_port]
                [distributed_rps] [backend_timeout_ms]
                [backend_connections_per_endpoint]
```

Environment variables: `INFERGATE_FRONTEND_IO_THREADS`, `INFERGATE_BACKEND_IO_THREADS`,
`INFERGATE_ACCESS_LOG`, `INFERGATE_DRAIN_SECS` (graceful-shutdown window, default 30).

Endpoints: `POST /v1/chat/completions`, `GET /healthz` (liveness, always 200 while the
process runs), `GET /readyz` (readiness, 503 once draining), `GET /metrics` (Prometheus text:
request outcome counters, a cumulative TTFT histogram, and a prefix-cache affinity histogram
plus hit / full-hit counters -- see below),
`POST /admin/prefix/forget`, `POST /admin/prefix/remember` and `POST /admin/prefix/clear`
(precise-mode LRU correction; scheduler mode only, 404 in direct mode).

`infergate_prefix_affinity` is a histogram (buckets `<=0.25 / <=0.5 / <=0.75 / <=1 / +Inf`) of the
scheduler-reported affinity of the backend each request was routed to, so `_sum / _count` is the
fleet-wide mean fraction of prompt blocks already resident and `1 - _count / scheduled_requests`
is the share of traffic the scheduler never scored. `infergate_prefix_cache_hits_total` counts
requests with affinity `> 0` (the same threshold the scheduler uses for its own hit flag) and
`infergate_prefix_cache_full_hits_total` those with affinity `= 1`, i.e. prompts that needed no
prefill at all. One observation per request that reached a scheduling decision, remote or local
fallback; requests rejected at the parser, failed picks and client disconnects before dispatch
stay out of the denominator. A proxy running in direct mode reports an empty series rather than
a stream of zeros. `run_infergate_scheduler_demo.sh` cross-checks these three against the
`affinity=` values in the access log.

`forget` and `remember` take `{"backend_id": "...", "blocks": ["<16-hex>", ...]}` or
`{"backend_id": "...", "messages": [...]}` (the proxy re-renders the messages through the same
64-byte hash chain), never both, and return `{"backend_id", "forgotten", "remembered", "remaining"}`
so the caller can tell whether the estimate was actually wrong: `forgotten` counts blocks that
were resident and are now gone, `remembered` counts blocks that were newly inserted. A zero count
means the LRU already agreed with the caller, so replayed feed events are safe in both directions.
`remember` goes through the same LRU as completions do, so pushing a full LRU evicts by age
rather than failing -- which mirrors what the engine itself must have done.

`clear` takes `{"backend_id": "..."}` **only** -- it addresses the whole backend, not a block
list, and a body carrying `blocks` or `messages` is rejected with 400 rather than silently
ignored (a stray body must never turn "fix two blocks" into "drop everything this backend
learned"). It returns the same result shape with `forgotten` = how many blocks were resident and
`remaining` = 0. This is what a vLLM `AllBlocksCleared` maps to: the scheduler empties its own
LRU in one step, so the adapter never needs a copy of it and there is no window between "read
the LRU" and "forget what we read" for a concurrent `BlockStored` to slip into. A replay reports
`forgotten=0`, which is a normal outcome (two clears with no traffic in between), not an error.
It is a separate RPC (`ClearPrefixBlocks`) rather than "forget with an empty list" on purpose:
an empty list must always mean "nothing", never "everything". Errors: 404 `backend_not_found`,
400 `invalid_request`, 405 `method_not_allowed`, 503 `scheduler_unavailable`.

## KV-event adapter (precise-mode event side)

`infer-kv-event-adapter` is a standalone process that turns vLLM's KV cache events into the
three correction calls above. One instance subscribes to one engine, so `--backend-id` is a
configuration fact rather than something it recovers from the payload.

```
vLLM (--enable-prefix-caching, kv events enabled)
  -> ZMQ PUB [topic, seq, msgpack KVEventBatch]        transport: not bundled
  -> infer-kv-event-adapter --backend-id llama-a --scheduler HOST:PORT
       InferGate::kv_events  decodeMsgpack -> decodeKvEventBatch -> translateBatch
       BlockStored(GPU)  -> RememberPrefixBlocks(block hashes, coalesced per batch)
       BlockStored(CPU/FS/OBJ) -> skipped (offload tier, not the prefix cache)
       BlockRemoved      -> ForgetPrefixBlocks(block hashes)
       AllBlocksCleared  -> ClearPrefixBlocks(backend) -- scheduler empties its own LRU
  -> scheduler RPC -> PrefixCacheLru
```

Ordering is preserved within a batch: anything still pending when an `AllBlocksCleared` arrives
is flushed *before* the clear, so `store, clear, store` reaches the scheduler as
remember, clear, remember and the final state equals the engine's.

The transport is deliberately not baked in: `libzmq` is not a dependency of this repository,
and the decoder plus translator are the parts with logic. The binary reads **length-prefixed
frames from stdin** (4-byte big-endian length, then one msgpack `KVEventBatch` -- exactly
vLLM's third ZMQ frame), so `socat` wired to a ZMQ SUB socket, or a Python one-liner, drives
the whole path. Decode is a dependency-free msgpack reader in `InferGate::kv_events`; its
fixtures are bytes produced by real `msgspec`, not hand-assembled.

Three schema facts the decoder relies on were verified against the encoder rather than assumed:
`EventBatch` is `array_like` (`[ts, events, dp_rank]`), but each event is a **map** with a
`"type"` key (`KVCacheEvent` does not set `array_like`); the `data_parallel_rank` slot is
emitted as **nil** when unset rather than omitted; and `block_hashes` are 32-byte **bin**
(sha256) or uint64 under `VLLM_KV_EVENTS_USE_INT_BLOCK_HASHES=1`. Unknown event types from a
newer vLLM are skipped, not failed. Talking to a scheduler that predates `ClearPrefixBlocks`
fails loudly (`kNotFound` on the method, non-zero adapter exit) rather than silently dropping
`AllBlocksCleared` events.

## Tests

The project includes parser, scheduler, auth/idempotency, telemetry, Redis contract and end-to-end proxy tests. New regression coverage includes:

- `infergate_redis_persistent_connection_test` — verifies two commands reuse one TCP connection;
- `infergate_backend_connection_pool_test` — verifies pool sizing and invalid configuration rejection;
- `infergate_multireactor_integration_test` — exercises four frontend Reactor loops under concurrent requests;
- `infergate_scheduler_aware_routing_test` — verifies runtime telemetry updates can change the selected backend and that fallback capability checks match the primary policy;
- `infergate_graceful_drain_integration_test` — SIGTERM mid-stream: `/readyz`→503, `/healthz` stays 200, new chat→503 `draining`, in-flight SSE completes with `[DONE]`, process exits on its own;
- `infergate_scheduler_idempotency_failure_retry_test` — now also asserts a backend 500 is passed through verbatim (status + body) rather than rewritten to 502;
- `infergate_idempotency_store_test` — RUNNING owner lease expires on `running_ttl` while a DONE replay cache survives on `done_ttl`; non-2xx responses are cached with their real status;
- `infergate_scheduler_core_test` — `backendRejectionCountsAsFailure` policy table and end-to-end EWMA error-rate impact of 4xx vs 5xx completions;
- `infergate_prefix_cache_lru_test` — LRU eviction order, `remember` refreshing recency, `forget`, `rememberCounted` reporting only new insertions, `clear` returning the resident count and leaving a reusable LRU, capacity shrink/disable, and that `affinity` stops at the first missing block;
- `infergate_openai_chat_completion_test` — `prefixCacheBlocks`: a multi-turn chain reproduces the previous turn's blocks verbatim as a prefix; one mutated byte changes every downstream block; role boundaries are hashed (`"ab"+"c" ≠ "a"+"bc"`);
- `infergate_scheduler_aware_routing_test` — end-to-end learned affinity through `SchedulerCore`: cold → tie-break, completed turn → 2/3 affinity on the same backend, divergent first block → 0, failed completion teaches nothing, expired lease teaches nothing. Also covers precise-mode correction in both directions: `forgetPrefixBlocks` on an absent block reports `forgotten=0`, forgetting the middle block drops affinity from 1.0 to 1/3 (the scan stops at the first hole), a later successful completion re-teaches the chain, and forgetting on another backend leaves the first one untouched; `rememberPrefixBlocks` pushes a chain the gateway never routed into one backend and the very next pick lands there with affinity 1.0, a replay reports `remembered=0` with the size unchanged, a partial chain reports only the new blocks, and forget/remember compose; `clearPrefixBlocks` returns exactly the resident count, reports `forgotten=0` on replay, leaves a *sibling* backend's LRU untouched, and the LRU is re-learnable afterwards;
- `infergate_scheduler_types_test` — `PrefixBlocksReport` / `PrefixBlocksResult` round-trip, including `0`, `0x0123456789abcdef` and all-ones hashes, malformed hash rejection, `remaining`/`forgotten`/`remembered` bounds, and that a result missing either counter is rejected so an old scheduler cannot answer a new proxy with a partial result;
- `infergate_kv_events_test` — the msgpack decoder pinned against the format (every int width, nil, bool, str vs bin, float32/64, fixarray/fixmap, truncated/hostile inputs) and four `KVEventBatch` fixtures produced by real `msgspec`: two GPU stores coalesce into one remember, a CPU-medium store is skipped, an unknown event type is skipped without failing the batch, `data_parallel_rank` arrives as nil, and int-mode hashes survive `0` / `0x0123456789abcdef` / `UINT64_MAX` through the bit-preserving round trip. `AllBlocksCleared` translates into a single `kClear` mutation with no block list, and `store, clear, store` in one batch is emitted as remember, clear, remember in that order;
- `infergate_kv_event_adapter_integration_test` — real scheduler + proxy + adapter binary. Python emits vLLM-shaped frames from stdin; the adapter reports `remembered=2` for two GPU blocks, skips the offloaded one, `forgotten=1` on `BlockRemoved`, and `forgotten=1 remaining=0` on `AllBlocksCleared`, then re-learns a block stored after the clear. The proxy's `/admin/prefix/*` endpoints are then used as an **independent oracle**: the adapter-remembered block answers `remembered=0` (already there), the adapter-forgotten block answers `forgotten=0` (already gone), the skipped block answers `remembered=1` (never entered), and a block that *survived* until the clear answers `remembered=1` -- proof the adapter's clear really emptied the LRU. The HTTP `clear` is exercised directly too: `forgotten=3` on a populated LRU, `forgotten=0` on replay, 400 on a body carrying `blocks`, 404 on an unknown backend.
- `run_infergate_metrics_test.sh` + `run_infergate_scheduler_demo.sh` — `/metrics` contract. The direct-mode proxy must expose the full affinity histogram *shape* while keeping every affinity series at zero, because no request reaches a scheduling decision there. The scheduler demo then cross-checks the live numbers against the access log: `_count` equals the number of `affinity=` lines, `_sum / _count` equals their mean to within the thousandth rounding, `hits_total` equals the number of lines with affinity `> 0`, `full_hits <= hits`, and the cumulative buckets are monotone with `le="1"` equal to `_count`.

For performance methodology, see `../docs/BENCHMARK_PLAN.md`.
