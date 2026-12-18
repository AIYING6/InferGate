# Architecture

## NebulaRPC + InferGate

```mermaid
flowchart LR
    C[OpenAI-compatible client]
    P[InferGate Proxy]
    A[Auth / Rate limit / Idempotency]
    SC[SchedulerClient]
    S[InferScheduler]
    R[(Redis optional shared state)]
    BP[BackendConnectionPool]
    B1[Model backend lane 1]
    B2[Model backend lane N]
    M[/healthz + /metrics]

    C -->|HTTP/1.1 JSON or SSE| P
    P --> A
    A <--> R
    A --> SC
    SC -->|NebulaRPC Pick / Renew / Complete| S
    SC --> BP
    BP --> B1
    BP --> B2
    P --> M
```

The HTTP request/response data path goes from the proxy to model backends. Scheduler RPCs form a separate control path. A successful remote pick owns a renewable scheduler lease until completion; local fallback is represented separately and does not masquerade as a remote lease.

### NebulaRPC layering

```mermaid
flowchart TD
    APP[RPC caller / server handler]
    RPC[RpcChannel / RpcServer / RpcCodec]
    TCP[TcpClient / TcpServer / TcpConnection]
    REACTOR[EventLoop / Channel / epoll]
    KERNEL[Linux sockets / eventfd / timerfd]

    APP --> RPC
    RPC --> TCP
    TCP --> REACTOR
    REACTOR --> KERNEL
```

Readiness-driven socket work remains on Reactor threads. Potentially blocking or application-level work is bounded and offloaded where appropriate.

### Scheduler lease lifecycle

```mermaid
sequenceDiagram
    participant P as Proxy
    participant S as Scheduler
    participant B as Backend

    P->>S: Pick(request requirements)
    S-->>P: backend + remote lease
    P->>B: OpenAI-compatible request
    loop while backend request is active
        P->>S: RenewLease(lease)
        S-->>P: OK
    end
    B-->>P: response / SSE completion
    P->>S: CompleteLease(metrics)
    S-->>P: OK
```

If the Proxy disappears, renewals stop and expiry reclaims capacity. Short control-plane failures are handled with bounded completion retry. Scheduler process restart remains a documented non-transparent boundary because active leases are in-memory. Lease IDs include a scheduler-process incarnation nonce, so a stale pre-restart renew/completion cannot collide with a lease whose local sequence number is reused after restart.

Outside the lease lifecycle the proxy exposes three correction entry points into the scheduler's *estimated* prefix state. `POST /admin/prefix/forget` is forwarded as RPC `ForgetPrefixBlocks` and drops blocks the engine no longer holds; `POST /admin/prefix/remember` is forwarded as RPC `RememberPrefixBlocks` and inserts blocks the engine holds that this gateway never routed; `POST /admin/prefix/clear` is forwarded as RPC `ClearPrefixBlocks` and empties the whole backend's LRU (the vLLM `AllBlocksCleared` mapping). All three are applied to the target backend's `PrefixCacheLru` under the registry lock, create no reservation, bypass no lease, and only bump the snapshot version when at least one block actually changed (a resident block being remembered again only refreshes recency). `clear` is addressed by backend and takes no block list -- the adapter cannot enumerate the scheduler's LRU, and a client-side enumerate-then-forget would race with concurrent `BlockStored` events -- and it is deliberately a separate RPC rather than `forget` with an empty list: an empty list must always mean "nothing", never "everything", so a coalescing bug in a feed can never wipe a backend's knowledge by accident. They exist so an operator or the KV-event adapter can push the learned LRU toward the engine's real state without touching the scoring path. The proxy does not keep a local LRU, so there is deliberately no local fallback -- if the scheduler is unreachable all three endpoints return 503 rather than reporting a no-op as success.

```mermaid
flowchart LR
    V[vLLM KV events<br/>msgpack KVEventBatch]
    Z[ZMQ SUB<br/>not bundled]
    A[infer-kv-event-adapter<br/>decode → translate]
    R[RememberPrefixBlocks<br/>BlockStored GPU]
    F[ForgetPrefixBlocks<br/>BlockRemoved]
    C[ClearPrefixBlocks<br/>AllBlocksCleared]
    L[PrefixCacheLru]

    V --> Z --> A
    A -->|coalesced per batch| R --> L
    A --> F --> L
    A --> C --> L
    A -.->|BlockStored CPU/FS/OBJ| X[skipped<br/>offload tier]
```

The adapter is a separate process, not a proxy thread: it has its own failure domain, can be restarted without touching the data path, and one instance maps to one engine (`--backend-id` is configuration, since vLLM puts no server identity in the event). It talks to the scheduler through the same `SchedulerClient` the proxy uses, so the RPC wire type, idempotency flag and no-local-fallback rule are identical to the HTTP path. The decoder (`InferGate::kv_events`) is a dependency-free msgpack reader whose fixtures are bytes produced by real `msgspec`; `libzmq` is not a dependency, so the transport end is stdin length-prefixed frames and a `socat`-style bridge.

