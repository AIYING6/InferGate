# NebulaRPC

NebulaRPC is a Linux C++20 asynchronous RPC framework used as the networking foundation for InferGate.

## Core architecture

```text
Service discovery snapshot
  -> endpoint
  -> RpcConnectionPool
  -> multiple RpcChannel/TcpClient connections
  -> request-id multiplexing
  -> deadline / cancellation / reconnect
```

## Design lineage

The low-level Reactor/networking layer is a reimplementation informed by muduo's
well-known Linux Reactor architecture. In particular, the `EventLoop`/`Channel`
separation, channel lifetime tying, epoll bookkeeping, buffer/readv strategy and
EMFILE idle-fd handling have clear muduo lineage. They are not presented as a novel
networking design. Attribution and license notes are tracked in
`../docs/PROJECT_PROVENANCE.md` and `../THIRD_PARTY_NOTICES.md`.

## Implemented capabilities

- epoll-based Reactor with `EventLoop`, `Channel`, timers and TCP abstractions;
- framed RPC protocol and metadata codec;
- request-id based multiplexing and pending-call lifecycle;
- deadlines and cancellation;
- C++20 coroutine task support;
- reconnect with exponential backoff;
- client-side PING/PONG heartbeat with half-open detection (`RpcChannel::setHeartbeatOptions`, off by default);
- `TCP_NODELAY` enabled by default on every established connection;
- protocol version field with explicit range validation and a written compatibility policy ([`../docs/PROTOCOL.md`](../docs/PROTOCOL.md));
- symmetric error handling: any decode error or role-inappropriate frame type closes the connection on both client and server (the client also fails all pending calls with the decoder's `Status` / `kProtocolError`);
- request metadata passthrough (`trace_id`, `caller`, `idempotent`) delivered to the server handler via `RpcRequestContext::metadata`;
- client-side automatic retry gated on `RpcCallOptions::idempotent` (`RpcChannel::setRetryOptions`): transport-only failures (no connection when sending, or connection closed before RESPONSE) are retried with exponential backoff up to `max_attempts` and within the call deadline; server errors, deadline, cancellation and protocol errors are never retried;
- retry and reconnect backoff jitter (`RpcRetryOptions::jitter_ratio`, `ReconnectOptions::jitter_ratio`, default ±20% symmetric around the nominal delay via `nebula/base/jitter.h`), so clients that shared a failure do not reconnect/retry in lockstep;
- retry token-bucket throttling (`RetryThrottler`, gRPC-style: each transport failure spends a token, each successful RPC recovers `token_ratio`, retries stop when tokens fall to `max_tokens / 2` or below) configurable per channel (`RpcChannel::setRetryThrottling`) or shared by all slots of a pool (`RpcConnectionPool::setRetryThrottling`); retry counters (`retry_attempts` / `retry_successes` / `retry_throttled`) are exposed on `RpcChannel` and aggregated in `ConnectionPoolStats` (retired-slot counters are carried over on eviction);
- server-side observability: `RpcServer::stats()` reports per-method call/error counts and handler latency histograms (recorded at call terminal state); `RpcServer::metricsText()` renders Prometheus text (0.0.4); `RpcServer::setAdminPort(port)` starts a minimal read-only HTTP admin endpoint on its own port and loop serving `GET /metrics`, `GET /readyz` (200 ready, 503 while draining) and `GET /status` (JSON), and stays reachable during GOAWAY drain;
- overload and backpressure protection: `RpcServer::setMaxConcurrentCalls(n)` rejects excess requests before dispatch with `kResourceExhausted` (counted as `rejected_overloaded`); `RpcServer::setConnectionHighWaterMark(bytes)` pauses reading a connection when its output buffer crosses the mark (`TcpConnection::pauseReading`) and resumes automatically once the buffer drains;
- least-in-flight connection selection (draining channels are skipped);
- bounded connection-pool wait queue;
- connection-pool health eviction: a slot with consecutive transport failures at or above `Endpoint::max_slot_failures` (default 3) is detached and replaced once in-flight calls drain, and `RpcConnectionPool::stats()` exposes call totals (`total_calls`/`successful_calls`/`failed_calls`/`evicted_slots`) plus per-slot failure counters;
- pool-level retry configuration (`RpcConnectionPool::setRetryOptions`): validated once and applied to existing slots and to slots created later;
- latency snapshots: `LatencyHistogram` (`include/nebula/rpc/latency_histogram.h`, 15 finite buckets + `+Inf` overflow, ~2.5% relative bucket width) exposed as `ConnectionPoolStats::latency` and per-slot `latency` (count/sum/min/max/mean and quantile estimates); quantiles return a bucket upper bound, so they are conservative and monotonic rather than linearly interpolated;
- server-side graceful drain (`RpcServer::startDrain()` / `RpcServer::drain(timeout)`): stops accepting, sends GOAWAY on live connections, replies `kUnavailable` to new REQUESTs, lets in-flight calls finish, half-closes idle connections, and on timeout cancels remaining handlers before force-closing; returns a `DrainReport`. Clients observe GOAWAY via `RpcChannel::draining()`, fail new calls fast, and the pool routes around draining slots; see [`../docs/PROTOCOL.md`](../docs/PROTOCOL.md);
- socket writes use `MSG_NOSIGNAL` (`net::sendNoSigPipe`), so a peer that resets a connection surfaces as `EPIPE` instead of raising `SIGPIPE` and killing the process;
- JSON service-discovery snapshots and reload support;
- unit/integration tests plus sanitizer/fuzz CI paths.

## Thread requirements

`RpcServer::start()` and the `RpcServer` destructor must run on the server's own
`EventLoop` thread: both `EventLoopThreadPool::start()` and `~TcpServer()` assert
`isInLoopThread()`. When the server lives on an `EventLoopThread`, wrap both in
`loop->queueInLoop(...)` and wait for completion before tearing the loop down.
`RpcChannel` has no such loop-affinity requirement for its public API: it is
thread-safe and internally hops to its EventLoop. The one exception is the
synchronous `RpcChannel::call()`: it blocks until the response arrives, so
calling it from the channel's own `EventLoop` thread would deadlock (the loop
could not run the reply it is waiting for). `RpcConnectionPool::call()` has the
same restriction. Both detect this and return `INVALID_ARGUMENT`
("... cannot run on the EventLoop thread") instead of blocking; use
`callAsync()` on the loop thread, or call `call()` from any other thread. A
channel must also be destroyed while its EventLoop is still running, since
releasing it tears down the underlying connection on that loop. The optional
admin HTTP endpoint (`setAdminPort`) runs on its own internal `EventLoopThread`
and does not share the RPC loop; configure it before `start()` and it is stopped
by the `RpcServer` destructor.

## Build

From repository root:

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build -R '^nebula_' --output-on-failure
```

`NEBULA_BUILD_BENCHMARKS` (default `ON`) adds three diagnostic targets:
`nebula_loop_bench`, `nebula_pool_bench` and `nebula_soak`.

`nebula_loop_bench` is a one-loop-per-thread scalability probe: an echo
`RpcServer` with `setThreadCount` swept over 0/1/2/4 while the client side is
over-provisioned, so the only variable is how many IO EventLoops own sockets.

`nebula_pool_bench` drives a shared `RpcConnectionPool` from multiple calling
threads and, in its retry arms, injects deterministic transport failures (the
server closes the connection every `--kick-every` requests) to compare
non-idempotent fail-fast calls against idempotent retry recovery, alongside
client-side and pool-latency-histogram percentiles.

`nebula_soak` is the long-running stability harness built on the same workload:
one shared `RpcConnectionPool` with idempotent retries and a wide retry token
bucket, a deterministic connection kill every `--kick-every` server calls, and
periodic samples of `/proc/self` RSS/open FDs plus pool and server counters. It
fails (non-zero exit) when any call fails, no fault was injected, server-side
active calls remain, or RSS/FD growth over the post-warmup baseline exceeds the
configured limits:

```bash
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DNEBULA_BUILD_TESTS=OFF -DNEBULA_BUILD_EXAMPLES=OFF
ninja -C build/release nebula_loop_bench nebula_pool_bench nebula_soak
bash scripts/run_nebula_loop_bench.sh build/release   # 0/1/2/4 arms, bench_stats.py per arm
bash scripts/run_nebula_pool_bench.sh build/release  # pool / retry_non_idempotent / retry_idempotent
bash scripts/run_nebula_soak.sh build/release        # 30 min by default; SOAK_SECONDS=3600 for 60 min
```

`nebula_soak` writes `soak.log`, `summary.json` and `samples.jsonl` into its
output directory; knobs (`SOAK_SECONDS`, `SOAK_SAMPLE_INTERVAL_SECONDS`,
`SOAK_WARMUP_SECONDS`, `SOAK_KICK_EVERY`, `SOAK_MAX_RSS_GROWTH_MB`,
`SOAK_MAX_FD_GROWTH`) are documented at the top of the script.

Results and interpretation live in `docs/BENCHMARK_RESULTS.md`; the 30-minute
soak record is in
[`../docs/evidence/nebula-rpc-soak-20261217/EVIDENCE_REPORT.md`](../docs/evidence/nebula-rpc-soak-20261217/EVIDENCE_REPORT.md).

## Verification snapshot

The latest verification matrix (Debug full `ctest`, ASan+UBSan, TSan, repeated
stress loops, sanitizer soak smokes and the libFuzzer codec run) is recorded in
[`../docs/evidence/nebula-rpc-verification-2026-12-17.md`](../docs/evidence/nebula-rpc-verification-2026-12-17.md).
The 30-minute fault-injected soak (pre-fix run found two retry/connect-wait
defects; post-fix run: 16,074,260 calls, 80,926 injected connection kills,
0 failures, RSS +124 KiB / FDs +2 over the 30 s baseline) is recorded in
[`../docs/evidence/nebula-rpc-soak-20261217/EVIDENCE_REPORT.md`](../docs/evidence/nebula-rpc-soak-20261217/EVIDENCE_REPORT.md).

## Current boundaries

- Linux only (epoll/eventfd/timerfd);
- no streaming RPC API yet;
- no production service registry/control plane;
- no cross-endpoint global load balancer;
- graceful drain is in-process only: `RpcServer::drain()` stops accepting, sends GOAWAY and finishes in-flight calls, but there is no registry deregistration, load-balancer coordination or `Retry-After` hint, and GOAWAY carries no payload (no last-stream-id / per-request rejection). After the drain timeout remaining handlers are cancelled cooperatively and connections are force-closed. The admin endpoint's `/readyz` flips to 503 as soon as draining starts, which is the intended hook for an external readiness probe;
- no TLS or authentication: the transport is plaintext TCP (the deployment model terminates TLS at an ingress in front);
- no automatic client-side retry for non-idempotent calls: `RpcCallOptions::idempotent` must be `true` to enable retries, and only transport-layer failures are retried (no hedging / racing across connections; no server-side deduplication, so an idempotent handler may execute more than once). Server-returned errors, deadline expiry, explicit cancellation and protocol errors are terminal; reconnect only restores subsequent calls;
- observability is pull-based and in-process: counters and fixed-bucket latency histograms (bucket-upper-bound quantile estimates, no interpolation) via `RpcConnectionPool::stats()`, `RpcServer::stats()` / `metricsText()`, `RpcChannel::heartbeatPingCount()` and stderr logs, optionally scraped over the read-only admin HTTP port (`/metrics`, `/readyz`, `/status`; GET only, one request per connection, no auth, binds 127.0.0.1 by default). There is no Prometheus scrape/retention pipeline, dashboard, alerting or distributed tracing, and the admin endpoint is a diagnostic surface rather than a general HTTP server;
- overload protection is server-wide (`setMaxConcurrentCalls`) plus per-connection output backpressure; there is no per-method or per-tenant admission control, rate limiter or circuit breaker, and a rejected overload request is not queued or retried by the server.
