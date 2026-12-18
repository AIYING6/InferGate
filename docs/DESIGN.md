# Design decisions and trade-offs

This document records the decisions that are most useful to revisit in a design review. It focuses on why a mechanism exists, what was rejected, and where the current boundary is.

## 1. NebulaRPC: epoll Reactor rather than an io_uring abstraction

NebulaRPC targets Linux and uses an epoll/eventfd/timerfd Reactor because the project goal is to make connection lifetime, readiness notification, backpressure, timers, and cross-thread wakeups explicit. The low-level shape is informed by muduo; see `PROJECT_PROVENANCE.md`.

An io_uring backend was not added because it would create a second asynchronous lifetime model without improving the current gateway evidence. The current interface is deliberately readiness-based. If storage or networking measurements show syscall submission/completion is the limiting factor, an io_uring experiment can be added behind a separate interface rather than mixed into the existing Poller.

## 2. RPC metadata: generated schema constants without a protobuf runtime dependency

`proto/rpc_metadata.proto` is the field-number source of truth. CMake runs `NebulaRPC/tools/generate_rpc_metadata_schema.py`, which generates the C++ constants consumed by `MetadataCodec`. The frame codec intentionally sees metadata as opaque bytes.

This keeps framing independent from metadata semantics and prevents schema-number drift without forcing the full protobuf runtime into a small binary protocol implementation.

## 3. Coroutine boundary

`Task<T>` is a single-consumer composition primitive for asynchronous RPC completion. Network readiness itself remains Reactor/callback driven; `Task<T>` is not presented as a general coroutine I/O runtime.

A socket/timer awaiter was considered but rejected for this scope because correct cancellation, connection teardown, thread affinity and double-resume prevention would require a second lifetime framework. The current callback/Reactor path is already tested and is the actual scheduling mechanism.

## 4. InferGate backend lanes: least-loaded rather than round-robin

Long SSE requests can pin an HTTP/1.1 connection. Each backend therefore has multiple lanes and dispatch selects the lane with the smallest queued/in-flight load. Round-robin was simpler but can send a short request behind a long stream even while another lane is idle.

The pool remains bounded. Endpoint churn is handled by a bounded LRU cache that only evicts idle pools; busy pools may temporarily exceed the target capacity rather than cancelling in-flight requests.

## 5. Scheduler state: indexed hot path and lazy immutable snapshots

Scheduling mutates runtime counters frequently, while external snapshot reads are comparatively rare. The registry therefore maintains:

- `backend_id -> vector index` for O(1)-average updates;
- `model -> candidate indices` so a pick only scores backends that serve the requested model;
- mutable runtime state under one lock;
- an immutable `BackendSnapshot` materialized lazily by `snapshot()` only when a reader asks for a newer version.

Authoritative registry reservations return the exact state version created in the same critical section. This avoids the previous race where `PickResult::policy_version` could describe a later unrelated snapshot, and removes an O(N) vector copy from every reserve/complete operation. The explicitly degraded SchedulerClient fallback is different: it routes from its last accepted immutable snapshot and therefore reports that cached snapshot version as an age/provenance marker, not a newly created registry-state version.

Lease expiration has two paths: the scheduler server runs a 100 ms EventLoop timer, and `pickEndpoint()` also reaps as a defensive fallback. The server owns and cancels the timer explicitly.

The indexed candidate set is the optimization boundary, not a claim of a zero-allocation picker. A successful reservation still returns a value copy of the selected backend, legacy `cached_prefixes` membership is a small linear scan of that backend's declared set, the learned block-affinity path is one hash lookup per leading block until the first miss (`PrefixCacheLru::affinity`, O(matched) not O(prompt)), and a rare `snapshot()` reader may materialize the full immutable vector. These costs stay explicit until a measured workload justifies a lighter reservation handle.

## 6. Redis: bounded blocking executor rather than synchronous Reactor I/O

The Redis client is intentionally synchronous, but Redis work never runs on the frontend Reactor. A bounded blocking executor and persistent connection pool isolate external blocking I/O and provide explicit overload behavior.

A full asynchronous RESP client would reduce worker usage but would duplicate another network state machine. The current design was chosen after the original connect-per-command/synchronous-Reactor path showed measurable tail-latency and connection churn.

## 7. Rate limiting boundary

The Redis limiter is a fixed-window counter (`INCR` + expiry) because it is small, atomic and easy to reason about across proxy instances. It can permit a burst around a window boundary. A sliding-window or token-bucket limiter is a valid future extension, but the current implementation is named and documented as fixed-window rather than presented as a general traffic shaper.

## 8. Observability

`GET /metrics` exposes Prometheus text metrics for request outcomes, active requests, a cumulative TTFT histogram, a prefix-cache affinity histogram with matching hit / full-hit counters (one observation per request that reached a scheduling decision), backend-pool queue depth, Redis executor queue depth, and telemetry pipeline errors/drops. JSONL telemetry and OTLP-compatible payload generation remain separate facilities.

The project intentionally does not claim an in-process OTLP exporter with batching/retry/backoff. TLS is also expected to terminate at an ingress/reverse proxy in the current deployment model.

## 9. Scope boundaries

The current scope does not add Raft, HTTP/2, a second io_uring networking stack, a general coroutine scheduler, or in-process TLS termination. Those are substantial independent systems, not check-box features. The repository prefers measured depth in the existing request, routing and lifecycle paths over expanding feature count.
