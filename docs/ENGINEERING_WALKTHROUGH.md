# Engineering walkthrough

Each section below is one concrete problem: the symptom, the diagnosis, the mechanism that addresses it and the trade-off it buys.

## 1. Backend head-of-line blocking

### Symptom

A single HTTP backend lane serialized otherwise independent inference requests. Tail latency grew rapidly once concurrency exceeded one active backend request.

### Change

InferGate moved from one backend lane to a bounded pool of independent HTTP lanes and selects a least-loaded lane for each request.

### Evidence

The recorded local workload improved from 9.93 to 39.77 req/s and reduced p99 latency from 1644 ms to 405 ms when moving from one to four backend lanes.

### Trade-off

More lanes consume more backend connections and memory. The pool is bounded, and `stop()` now has an explicit terminal lifecycle so teardown cannot race with new submissions.

## 2. Blocking Redis work on a Reactor

### Symptom

Synchronous Redis work occupied an event-loop thread. Unrelated network readiness could not be serviced while that call blocked.

### Change

Blocking Redis operations were moved to a bounded executor backed by persistent connections. The Reactor keeps ownership of readiness-driven socket work instead of arbitrary blocking service calls.

### Evidence

The recorded local workload improved from 47.65 to 192.25 req/s while Redis connection count dropped from 100 to 4.

### Trade-off

Offloading introduces another queue and lifecycle to bound. Queue capacity and shutdown behavior therefore matter as much as the Redis call itself.

## 3. Scheduler capacity ownership

### Problem

A scheduler must avoid both leaked capacity after a proxy failure and premature capacity release while a long inference is still executing.

### Mechanism

A successful remote pick creates a lease. The proxy renews the lease while the backend request remains active and sends a completion when the request ends. Expiry reclaims capacity after proxy/control-path failure.

The scheduler also separates two concepts that must not share one boolean: a remotely selected degraded backend and a local fallback decision after scheduler RPC failure.

### Failure semantics

- remote healthy/degraded/half-open picks all retain remote lease ownership;
- local snapshot fallback does not pretend to own a remote lease;
- bounded completion retry preserves accounting through short control-plane failures;
- scheduler process restart still loses in-memory leases and is explicitly documented as non-transparent;
- lease IDs are namespaced by scheduler process incarnation, fencing stale pre-restart renew/completion messages from newly issued leases.

## 4. Idempotency ownership and stale writers

### Problem

A key and payload fingerprint alone cannot identify one execution attempt. After TTL expiry, an old request could otherwise complete a newer request using the same idempotency key.

### Mechanism

Each STARTED request receives an attempt token. `complete` and `abort` are conditional on key, fingerprint, state and attempt token. This is a fencing-style ownership check.

RUNNING entries use fixed owner-lease expiry: a duplicate observer receives `IN_PROGRESS` but cannot extend the crashed owner's lifetime indefinitely.

### Trade-off

The store intentionally distinguishes execution ownership from completed-response retention. It is not a distributed transaction system.

## 5. Prefix-cache-aware routing without a tokenizer

### Problem

Under prefix caching, a backend that already holds a prompt's KV blocks skips that part of prefill. A gateway that routes by load alone sends a multi-turn conversation's second turn to whichever backend is idle, so the engine that paid for turn one never gets to reuse it. The scheduler needs to know *which backend holds which prefixes* -- but the gateway is OpenAI-compatible and deliberately ships no tokenizer, so it cannot compute the engine's block hashes.

### Mechanism

Two layers, each exact in its own domain.

**Estimated (request side).** The prompt is rendered into `role\0content\0...`, cut into 64-byte blocks, and chained with FNV-1a so that block *i*'s hash covers blocks 0..*i*. Every backend owns a `PrefixCacheLru` of these chains, learned from *successful* completions it was routed (a failed or expired request teaches nothing -- its KV may never have been written). A pick scores each backend by *contiguous* affinity: the scan stops at the first missing block, because a cached block the engine cannot reach from the start of the prompt is worth zero. Affinity discounts the input's KV demand at `(1 - 0.5 × affinity)`, capped at half because output and attention state still grow the cache.

**Precise (event side).** Three correction RPCs -- `ForgetPrefixBlocks`, `RememberPrefixBlocks`, `ClearPrefixBlocks` -- push the LRU toward the engine's real block table in both directions plus a whole-backend reset. Each answers `forgotten` / `remembered` / `remaining`, so an operator or a feed can tell whether the estimate was actually wrong (zero means the LRU already agreed). `infer-kv-event-adapter` drives them from vLLM's `BlockStored` / `BlockRemoved` / `AllBlocksCleared` events. `ClearPrefixBlocks` is a separate RPC rather than "forget with an empty list": an empty list must always mean "nothing", never "everything", so a coalescing bug in a feed can never wipe a backend's knowledge by accident. It also removes a race -- the adapter cannot enumerate the scheduler's LRU, and a client-side read-then-forget would race with concurrent stores.

### Evidence

Against a real `llama-server` (Qwen2.5-1.5B, CPU): scheduler `affinity` tracked engine `cached_tokens` monotonically on every request, and two live backends kept sessions pinned with cold-to-warm TTFT 757→175 ms and 1,063→183 ms. The adapter's e2e uses the proxy's HTTP endpoints as an independent oracle: a block the adapter remembered answers `remembered=0` over HTTP, one it cleared answers `remembered=1` afterwards.

### Trade-off

The two layers do not share a hash domain. vLLM hashes `(parent_hash, token_ids)` with sha256; the estimated mode hashes text with FNV-1a. The adapter compresses engine hashes to a uint64 and never translates -- that would need a tokenizer. Events are therefore exact about *what the engine holds* but address LRU entries the estimated router never created, unless the request side also fills `prefix_blocks` from the engine's hashes. This boundary is also recorded in `LIMITATIONS.md`.

## 6. Claim boundaries

- NebulaRPC does not claim a novel Reactor design; the low-level networking structure has explicit muduo lineage.
- InferGate does not claim GPU-kernel or model-runtime acceleration.
- Synthetic scheduler results do not substitute for a real serving backend campaign.

The strongest claims in this repository are narrower: specific bottlenecks were reproduced, mechanisms were changed, and the same local workload was rerun with correctness gates intact.
