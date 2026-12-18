# Code tour

This document is the shortest path through the repository. It is organized by request/data flow rather than by directory listing.

## If you only have 10 minutes

Read these paths in order:

1. `InferGate/apps/infergate_proxy/main.cpp` — process wiring and top-level gateway configuration.
2. `InferGate/src/proxy/proxy_server.cpp` — request lifecycle, routing, cancellation and streaming handoff.
3. `InferGate/src/scheduler/scheduler_core.cpp` — backend filtering, ranking, renewable lease ownership and accounting.
4. `NebulaRPC/src/rpc/rpc_channel.cpp` + `NebulaRPC/src/rpc/rpc_server.cpp` — multiplexed client calls and server dispatch/cancellation.

## NebulaRPC request path

```text
application
  -> RpcChannel
  -> RpcCodec
  -> TcpClient / connection pool
  -> TcpConnection
  -> Channel
  -> EventLoop
  -> epoll

server epoll readiness
  -> TcpConnection
  -> RpcCodec
  -> RpcServer
  -> bounded worker pool
  -> registered handler
  -> response framing
```

Recommended files:

- `NebulaRPC/include/nebula/net/event_loop.h`
- `NebulaRPC/src/net/event_loop.cpp`
- `NebulaRPC/src/net/channel.cpp`
- `NebulaRPC/src/net/tcp_connection.cpp`
- `NebulaRPC/src/rpc/rpc_codec.cpp`
- `NebulaRPC/src/rpc/rpc_channel.cpp`
- `NebulaRPC/src/rpc/rpc_server.cpp`

Questions this path answers:

- Why are socket readiness callbacks kept on the Reactor while user handlers are offloaded?
- How are multiple in-flight RPC calls multiplexed on one connection?
- What happens to a pending call on timeout, disconnect, reconnect or server shutdown?
- Where is backpressure applied when workers or connections are saturated?

## InferGate request path

```text
HTTP client
  -> frontend Reactor
  -> OpenAI request parser
  -> authentication / rate limit / idempotency
  -> SchedulerClient
       -> InferScheduler RPC
       -> capability filter + ranking
       -> contiguous prefix-block affinity vs. per-backend PrefixCacheLru
       -> renewable remote lease
  -> BackendConnectionPool
  -> OpenAI-compatible backend
  -> buffered JSON or SSE relay
  -> completion / abort accounting (success teaches the LRU the prompt's block chain)
```

Recommended files:

- `InferGate/src/proxy/proxy_server.cpp`
- `InferGate/src/openai/chat_completion.cpp` (`prefixCacheBlocks`: the FNV-1a block chain)
- `InferGate/src/security/idempotency_store.cpp`
- `InferGate/src/backend/backend_connection_pool.cpp`
- `InferGate/src/scheduler/scheduler_client.cpp`
- `InferGate/src/scheduler/scheduler_core.cpp`
- `InferGate/src/scheduler/scheduler_server.cpp`
- `InferGate/src/scheduler/backend_registry.cpp` (`reserveBest`: affinity → score → pick; `completeReservation`: learn on success)
- `InferGate/src/scheduler/prefix_cache_lru.cpp`
- `InferGate/src/kv_events/prefix_translator.cpp` (vLLM event → remember / forget / clear)
- `InferGate/apps/infer_kv_event_adapter/main.cpp`

Important invariants:

- local fallback is distinct from a remotely selected degraded backend;
- a remote lease is renewed while the backend request is active;
- completion is retried for bounded control-plane failures;
- idempotency completion/abort requires the original attempt token;
- observing a RUNNING idempotency entry does not extend the dead owner's lease;
- slow clients cannot grow an unbounded output queue;
- affinity counts only the *contiguous* prefix: the first missing block ends the scan;
- a failed or expired request teaches the LRU nothing; only a successful completion does;
- `forget` / `remember` / `clear` never fall back to a proxy-local copy -- the LRU lives in the scheduler, so a proxy-side no-op would report success falsely;
- `clear` is its own RPC and takes no block list: an empty list must mean "nothing", never "everything".

## Correctness and evidence entry points

- `docs/evidence/README.md` — index of recorded verification and soak evidence.
- `docs/BENCHMARK_RESULTS.md` — completed repository-local measurements.
- `docs/BENCHMARK_PLAN.md` — matched-baseline rules.
- `docs/LIMITATIONS.md` — explicit non-goals and failure boundaries.
- `scripts/run_soak.sh` — mixed InferGate + NebulaRPC soak harness (RSS/FD/request-failure gates).
- `scripts/run_nebula_soak.sh` — standalone NebulaRPC fault-injected soak (30 min default, 60 min via `SOAK_SECONDS=3600`).
- `scripts/run_infergate_real_backend_benchmark.sh` — real OpenAI-compatible streaming replay.
