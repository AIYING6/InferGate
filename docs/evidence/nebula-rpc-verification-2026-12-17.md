# NebulaRPC verification snapshot (2026-12-17)

Scope: NebulaRPC only. Host: WSL2 Ubuntu 24.04, 8 vCPU shared Windows host,
GCC 13.3.0, Debug builds. These are snapshot results, not a soak or a
production-stability claim.

## Test and sanitizer matrix

| Check | Build tree | Command | Result |
|---|---|---|---|
| Full repository ctest (Debug) | `/root/build/portfolio` | `ctest --output-on-failure` | 136/136 passed, 245 s (post-fix rerun) |
| Debug stress (new tests + graceful + pool) | same | 10 repeated runs of each of `retry_throttle`, `server_observability`, `server_protection`, `graceful_shutdown`, `connection_pool` tests | 50/50 passed |
| Backoff-overlap regression case | Debug / ASan+UBSan / TSan | repeated runs of `nebula_retry_throttle_test` (5 Debug + 3 ASan + 3 TSan) | 11/11 passed |
| ASan + UBSan (NebulaRPC + InferGate) | `/root/build/nebula-it-asan` (`NEBULA_ENABLE_ASAN=ON`, `NEBULA_ENABLE_UBSAN=ON`) | `ASAN_OPTIONS=detect_leaks=1:abort_on_error=1:detect_stack_use_after_return=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ctest -R "^(nebula_\|infergate_)" --output-on-failure` | 62/62 passed, 37 s (post-fix rerun) |
| ASan + UBSan stress (retry throttle / observability / protection) | same | 5 repeated runs of each binary | 15/15 passed |
| ASan + UBSan soak smoke | same | 15 s `nebula_soak --client-threads 2 --kick-every 100 --max-rss-growth-mb 4096` | 31,809 calls, 0 failed, 321 kicks, 0 sanitizer reports |
| TSan (NebulaRPC + InferGate) | `/root/build/nebula-tsan` (`NEBULA_ENABLE_TSAN=ON`) | `TSAN_OPTIONS=halt_on_error=1:history_size=7 setarch $(uname -m) -R ctest -R "^(nebula_\|infergate_)" --output-on-failure` | 43/43 passed, 14 s (post-fix rerun) |
| TSan stress (retry throttle / observability / protection / graceful / pool) | same | 5 repeated runs of each binary | 25/25 passed |
| TSan stress: graceful shutdown / connection pool / RPC integration | same | 10 repeated runs of each binary (earlier cycle) | 30/30 passed |
| TSan soak smoke | same | 15 s `nebula_soak --client-threads 2 --kick-every 100 --max-rss-growth-mb 4096` | 17,634 calls, 0 failed, 178 kicks, 0 ThreadSanitizer warnings |
| libFuzzer codec (2026-12-16 run) | `/root/build/nebula-fuzz` (Clang `-fsanitize=fuzzer,address,undefined`) | `nebula_rpc_codec_fuzz <corpus> -max_total_time=60 -rss_limit_mb=1024` | 5,280,073 executions, ~86.5k exec/s, peak RSS 490 MB, 0 crashes / 0 sanitizer reports |

Notes:

- The debug full `ctest` now runs 136 tests: the newest additions are
  `nebula_retry_throttle_test`, `nebula_server_observability_test` and
  `nebula_server_protection_test` (19 unit-test binaries plus the integration
  tests; 26 NebulaRPC ctest entries in total).
- The combined sanitizer runs cover both projects: ASan+UBSan 62 = 26 NebulaRPC
  + 36 InferGate; TSan 43 = 20 NebulaRPC + 23 InferGate (the TSan tree registers
  a subset of the NebulaRPC tests).
- This cycle added: ±20% retry/reconnect jitter (`base::applyJitter`), gRPC-style
  retry token-bucket throttling (`RetryThrottler`, pooled via
  `RpcConnectionPool::setRetryThrottling`) with retry counters, server-side
  per-method metrics + Prometheus text (`RpcServer::stats()` / `metricsText()`),
  a minimal read-only admin HTTP endpoint (`/metrics`, `/readyz`, `/status`),
  server-wide max-concurrent-call overload rejection, and per-connection
  high-water-mark read pausing with automatic resume. The 30-minute
  fault-injected `nebula_soak` run then exposed two further defects in the
  retry/connect wait paths (items 6 and 7 below); both are fixed and the
  post-fix 30-minute soak is recorded in
  [`nebula-rpc-soak-20261217/EVIDENCE_REPORT.md`](nebula-rpc-soak-20261217/EVIDENCE_REPORT.md).
  The seven defects below are the complete list.
- The CI TSan job selects `nebula_connection_pool_test`,
  `nebula_graceful_shutdown_test` and `nebula_rpc_integration_test`.
- `setarch -R` is needed on this WSL2 host to avoid TSan's ASLR mapping error;
  it does not change test behavior.
- The ASan/UBSan run above covers the NebulaRPC test set; MiniKV's
  sanitizer runs are tracked separately. Debug full `ctest` covers all three
  projects.
- Benchmarks: `nebula_loop_bench` + `scripts/run_nebula_loop_bench.sh`
  and `nebula_pool_bench` + `scripts/run_nebula_pool_bench.sh` (Release,
  `NEBULA_BUILD_BENCHMARKS=ON`); both were rerun on the final revision with
  ±20% jitter enabled and 5-run medians are in
  [`../BENCHMARK_RESULTS.md`](../BENCHMARK_RESULTS.md).
- Long-running soak: `nebula_soak` + `scripts/run_nebula_soak.sh` (30 minutes
  by default, `SOAK_SECONDS=3600` for 60 minutes). The pre-fix run
  (16,336,472 calls, 6 failures) exposed defects 6 and 7; the post-fix run
  (16,074,260 calls, 80,926 injected connection kills, 0 failures, RSS +124 KiB
  / FDs +2 over the 30 s baseline) is recorded in
  [`nebula-rpc-soak-20261217/EVIDENCE_REPORT.md`](nebula-rpc-soak-20261217/EVIDENCE_REPORT.md).

## Concurrency and robustness defects found and fixed in this cycle

1. **TcpClient close-callback lifetime race** (`src/net/tcp_client.cpp`):
   releasing the last `shared_ptr<RpcChannel>` inside `connection_callback_`
   could destroy `TcpClient` before the close callback ran. The callback now
   queues `connectDestroyed()` directly when the owner weak pointer expired, so
   the poller never keeps a stale fd-to-Channel entry.
2. **RpcConnectionPool lost wakeup** (`src/rpc/connection_pool.cpp`):
   `notify_all()` without holding `mutex_` could be lost between a waiter's
   state check and blocking. `state_generation_` is now incremented under
   `mutex_` on release / connection state change / stop, and waiters use a
   predicate `wait_until` on the snapshotted generation.
3. **TcpClient reconnect-option data race** (`src/net/tcp_client.cpp, found by TSan`):
   `setReconnectOptions()` wrote `reconnect_options_` / `next_reconnect_delay_`
   while the EventLoop read them during reconnect scheduling. Both fields are
   guarded by `mutex_`, with option/delay snapshotted in the lock and the
   reconnect callback invoked outside it.
4. **RpcChannel retry-context startup race** (`src/rpc/rpc_channel.cpp, found by
   the `retry_idempotent` arm of `nebula_pool_bench`): an idempotent call
   intermittently failed with `UNAVAILABLE: RPC TCP connection closed` (about one
   in a few thousand calls, roughly one benchmark run in nine) even though
   `idempotent = true`. `beginCall()` inserts the `PendingCall` from the caller
   thread and queues `startCallInLoop()`, which is what creates the entry in
   `retry_contexts_`. If the loop thread ran the connection-close path first,
   `failAllPending()` called `handleTransportFailure()`, found no retry context
   for that request id, and completed the call terminally. The fix leaves the
   pending call in `pending_calls_` when the context is absent and returns;
   `startCallInLoop()` then runs against an unavailable connection and follows
   the retry/terminal logic itself. After the fix a 12-run stress loop was
   clean, and the 5/5 formal benchmark sweep recorded `failed = 0` in the
   idempotent arm (20,000 calls per run).
5. **SIGPIPE on peer reset** (`src/net/socket.cpp`, `src/net/buffer.cpp`,
   `src/net/tcp_connection.cpp`, found by `nebula_pool_bench` under reconnect
   churn): socket writes used `::write()`. When a peer closed or reset the
   connection while the process was writing (common in the retry benchmark, where
   connections are killed every 200 requests), the kernel raised `SIGPIPE` and
   terminated the benchmark process (exit code -13) before the existing
   `EPIPE`/`ECONNRESET` handling in `TcpConnection::sendInLoop` could run. All
   socket writes now go through `net::sendNoSigPipe()` (`::send(..., MSG_NOSIGNAL)`
   in `src/net/socket.cpp`), which turns the condition into `-1`/`EPIPE`;
   regression coverage in `tests/buffer_test.cpp` writes to a socketpair whose
   peer is already closed and asserts `EPIPE` without process termination.
6. **Duplicate retry timer for a call waiting in backoff**
   (`src/rpc/rpc_channel.cpp`, found by the first 30-minute `nebula_soak` run):
   of 16,336,472 calls, 6 failed; the logged failures were 4 x
   `PROTOCOL_ERROR: Duplicate request_id received on one connection` and 1 x
   `UNAVAILABLE: RPC connection is unavailable`. Root cause of the duplicate:
   a call waiting in retry backoff stays in `pending_calls_` so `cancel()` and
   the deadline timer still work. If the replacement connection was also
   closed before the backoff timer fired, `failAllPending()` took the
   backoff-waiting call and passed it to `handleTransportFailure()` again,
   which armed a second retry timer. Both timers then fired and sent the same
   `request_id` twice on the next connection; the server's active-call key
   (`connection pointer + request_id`) rejected the second REQUEST with
   `PROTOCOL_ERROR`. `RetryContext::retry_scheduled` now tracks the single
   armed timer: `handleTransportFailure()` re-inserts a backoff-waiting call
   without treating the unrelated connection close as a new failure,
   `retryAttemptInLoop()` clears the flag before sending, and an old timer
   never sends. Regression case in `tests/retry_throttle_test.cpp`:
   "a connection close during retry backoff does not arm a second retry".
7. **Synchronous call wait raced a flapping connection**
   (`RpcChannel::call()`, `src/rpc/rpc_channel.cpp`, found by the same soak
   run): the initial `wait_until` predicate combined `connection_` (read under
   `connection_mutex_`) with `connection_->connected()` (updated on the loop
   thread). If the connection closed between the predicate evaluating true and
   the post-wait check, the call returned `UNAVAILABLE` immediately instead of
   waiting for the reconnect within its deadline (1 failure in 16.3M calls).
   The wait now loops: a connection that flaps before the post-check sends the
   caller back to `wait_until` until the connection is stable, the channel is
   draining/stopped, or the deadline expires.

A test-only TSan finding was also fixed: the stack-allocated `HoldGate` in
`tests/connection_pool_test.cpp` now waits for server-side handlers to exit
before destruction.

## Benchmark reference

NebulaRPC loop-scalability numbers (0/1/2/4 IO EventLoops, 200k requests per
run, five runs per arm) are recorded in
[`../BENCHMARK_RESULTS.md`](../BENCHMARK_RESULTS.md). Earlier sweeps reached
208-209k req/s at 4 IO loops vs 52-60k at 0 loops (p99 2.3-2.6 ms vs 4.2-9.1 ms).
The final-revision rerun on the same shared host (busier at the time) measured
48,204 / 51,499 / 96,690 / 154,204 req/s for 0/1/2/4 loops — 2.01x at 2 loops and
3.20x at 4 loops, with p50 falling from 2.11 ms to 0.56 ms. Absolute req/s moved
down uniformly with host load (4-loop spread 40%); the cross-arm ratio is the
stable signal.

Pool/retry numbers (Release, 5 runs per arm, 20k requests per run, 4 caller
threads, final-revision rerun with default ±20% retry/reconnect jitter) are in
the same file: steady-state pool 16,011 req/s median with 0 failures; injected
connection kills (every 200th request) with non-idempotent calls fail 110 calls
(108-119) fast with `kUnavailable`; the same kills with idempotent calls recover
all 20,000 calls (0 failures in 5/5) at 6,731 req/s median with client p99
~11.6 ms / pool p99 25 ms, versus 4,598 req/s and ~30.7 ms in the earlier
fixed-backoff sweep. Absolute values were measured on a shared WSL2 host with
14-36% spread and are directional.
