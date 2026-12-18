#!/usr/bin/env bash
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
BUILD=${1:-$ROOT/build/release}
OUT=${2:-${TMPDIR:-/tmp}/infergate-gateway-baseline}
REQUESTS=${GATEWAY_BENCH_REQUESTS:-2000}
CONCURRENCY=${GATEWAY_BENCH_CONCURRENCY:-16}
BACKEND_DELAY_MS=${GATEWAY_BENCH_BACKEND_DELAY_MS:-0}
BACKEND_CONNECTIONS=${GATEWAY_BENCH_BACKEND_CONNECTIONS:-$CONCURRENCY}
BACKEND_PORT=${GATEWAY_BENCH_BACKEND_PORT:-19101}
NGINX_PORT=${GATEWAY_BENCH_NGINX_PORT:-19102}
INFERGATE_PORT=${GATEWAY_BENCH_INFERGATE_PORT:-19103}

BACKEND_BIN="$BUILD/bin/infer-mock-backend"
PROXY_BIN="$BUILD/bin/infergate-proxy"
NGINX_BIN=$(command -v nginx || true)
[[ -x "$BACKEND_BIN" ]] || { echo "missing $BACKEND_BIN" >&2; exit 2; }
[[ -x "$PROXY_BIN" ]] || { echo "missing $PROXY_BIN" >&2; exit 2; }
[[ -x "$NGINX_BIN" ]] || { echo "nginx not found" >&2; exit 2; }
for value in "$REQUESTS" "$CONCURRENCY" "$BACKEND_CONNECTIONS"; do
  [[ "$value" =~ ^[1-9][0-9]*$ ]] || { echo "positive integer required" >&2; exit 2; }
done
[[ "$BACKEND_DELAY_MS" =~ ^[0-9]+$ ]] || { echo "delay must be non-negative" >&2; exit 2; }

mkdir -p "$OUT"
WORK=$(mktemp -d)
BACKEND_LOG="$OUT/backend.log"
PROXY_LOG="$OUT/infergate.log"
NGINX_LOG="$OUT/nginx-error.log"

cleanup() {
  for pid in "${PROXY_PID:-}" "${NGINX_PID:-}" "${BACKEND_PID:-}"; do
    [[ -n "$pid" ]] && kill "$pid" 2>/dev/null || true
  done
  for pid in "${PROXY_PID:-}" "${NGINX_PID:-}" "${BACKEND_PID:-}"; do
    [[ -n "$pid" ]] && wait "$pid" 2>/dev/null || true
  done
  rm -rf "$WORK"
}
trap cleanup EXIT

cat >"$WORK/nginx.conf" <<NGINX
worker_processes 1;
daemon off;
master_process off;
pid $WORK/nginx.pid;
error_log $NGINX_LOG warn;
events { worker_connections 4096; }
http {
  access_log off;
  upstream mock_backend {
    server 127.0.0.1:$BACKEND_PORT;
    keepalive 64;
  }
  server {
    listen 127.0.0.1:$NGINX_PORT;
    location / {
      proxy_http_version 1.1;
      proxy_set_header Connection "";
      proxy_set_header Host 127.0.0.1;
      proxy_pass http://mock_backend;
    }
  }
}
NGINX

"$BACKEND_BIN" "$BACKEND_PORT" "$BACKEND_DELAY_MS" 200 >"$BACKEND_LOG" 2>&1 &
BACKEND_PID=$!
"$NGINX_BIN" -c "$WORK/nginx.conf" -p "$WORK" >"$OUT/nginx-stdout.log" 2>&1 &
NGINX_PID=$!
"$PROXY_BIN" "$INFERGATE_PORT" 127.0.0.1 "$BACKEND_PORT" 262144 1048576 direct - local 127.0.0.1 6379 1000 30000 "$BACKEND_CONNECTIONS" >"$PROXY_LOG" 2>&1 &
PROXY_PID=$!

python3 - "$BACKEND_PORT" "$NGINX_PORT" "$INFERGATE_PORT" "$REQUESTS" "$CONCURRENCY" "$BACKEND_DELAY_MS" "$BACKEND_CONNECTIONS" "$OUT" <<'PY'
import concurrent.futures
import http.client
import json
import math
import pathlib
import statistics
import sys
import time

backend_port, nginx_port, infergate_port = map(int, sys.argv[1:4])
requests, concurrency, delay_ms, backend_connections = map(int, sys.argv[4:8])
out = pathlib.Path(sys.argv[8])

BODY = json.dumps({
    "model": "gateway-baseline-model",
    "messages": [{"role": "user", "content": "benchmark"}],
    "stream": False,
    "max_tokens": 8,
}, separators=(",", ":")).encode()
HEADERS = {"Content-Type": "application/json", "Connection": "keep-alive"}


def one_post(port, conn=None, timeout=10):
    own = conn is None
    if own:
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    started = time.perf_counter()
    conn.request("POST", "/v1/chat/completions", BODY, HEADERS)
    response = conn.getresponse()
    payload = response.read()
    elapsed_ms = (time.perf_counter() - started) * 1000.0
    valid = response.status == 200
    if valid:
        try:
            valid = bool(json.loads(payload).get("choices"))
        except Exception:
            valid = False
    if own:
        conn.close()
    return elapsed_ms, valid


def wait_ready(port):
    deadline = time.time() + 15
    while time.time() < deadline:
        try:
            _, ok = one_post(port, timeout=1)
            if ok:
                return
        except Exception:
            time.sleep(0.05)
    raise RuntimeError(f"port {port} did not become ready")


def percentile(values, q):
    if not values:
        return 0.0
    values = sorted(values)
    pos = min(len(values) - 1, max(0, math.ceil(q * len(values)) - 1))
    return values[pos]


def run_case(name, port):
    wait_ready(port)
    # Warm every connection path before measurement.
    warm = max(concurrency * 2, 32)
    with concurrent.futures.ThreadPoolExecutor(max_workers=concurrency) as pool:
        list(pool.map(lambda _: one_post(port)[1], range(warm)))

    assignments = [[] for _ in range(concurrency)]
    for i in range(requests):
        assignments[i % concurrency].append(i)

    def worker(items):
        latencies = []
        ok = 0
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=max(10, delay_ms / 1000 + 5))
        try:
            for _ in items:
                latency, valid = one_post(port, conn=conn)
                latencies.append(latency)
                ok += int(valid)
        finally:
            conn.close()
        return latencies, ok

    started = time.perf_counter()
    with concurrent.futures.ThreadPoolExecutor(max_workers=concurrency) as pool:
        chunks = list(pool.map(worker, assignments))
    elapsed = time.perf_counter() - started
    latencies = [v for chunk, _ in chunks for v in chunk]
    ok = sum(v for _, v in chunks)
    result = {
        "name": name,
        "requests": requests,
        "concurrency": concurrency,
        "backend_delay_ms": delay_ms,
        "success": ok,
        "failed": requests - ok,
        "elapsed_seconds": elapsed,
        "throughput_rps": requests / elapsed,
        "latency_ms": {
            "mean": statistics.fmean(latencies),
            "p50": percentile(latencies, 0.50),
            "p95": percentile(latencies, 0.95),
            "p99": percentile(latencies, 0.99),
        },
    }
    (out / f"{name}.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
    print("GATEWAY_BASELINE", json.dumps(result, sort_keys=True))
    if ok != requests:
        raise RuntimeError(f"{name}: {requests - ok} requests failed")
    return result

results = [
    run_case("direct", backend_port),
    run_case("nginx", nginx_port),
    run_case("infergate", infergate_port),
]
summary = {
    "requests": requests,
    "concurrency": concurrency,
    "backend_delay_ms": delay_ms,
    "infergate_backend_connections": backend_connections,
    "results": results,
}
(out / "summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")

base = results[0]
for result in results[1:]:
    result["throughput_vs_direct"] = result["throughput_rps"] / base["throughput_rps"]
    result["p99_overhead_ms_vs_direct"] = result["latency_ms"]["p99"] - base["latency_ms"]["p99"]

print("\nname       throughput_rps    p50_ms    p95_ms    p99_ms")
for r in results:
    print(f"{r['name']:<10} {r['throughput_rps']:>14.2f} {r['latency_ms']['p50']:>9.2f} {r['latency_ms']['p95']:>9.2f} {r['latency_ms']['p99']:>9.2f}")
PY

echo "GATEWAY_BASELINE_OK out=$OUT"
