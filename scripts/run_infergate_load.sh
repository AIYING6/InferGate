#!/usr/bin/env bash
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
BUILD=${1:-$ROOT/build}
OUT=${2:-$ROOT/benchmark-output/infergate-load}
REQUESTS=${INFERGATE_LOAD_REQUESTS:-200}
CONCURRENCY=${INFERGATE_LOAD_CONCURRENCY:-16}
BACKEND_PORT=${INFERGATE_LOAD_BACKEND_PORT:-19091}
PROXY_PORT=${INFERGATE_LOAD_PROXY_PORT:-18081}
BACKEND_DELAY_MS=${INFERGATE_LOAD_BACKEND_DELAY_MS:-0}
BACKEND_CONNECTIONS=${INFERGATE_LOAD_BACKEND_CONNECTIONS:-4}

BACKEND_BIN="$BUILD/bin/infer-mock-backend"
PROXY_BIN="$BUILD/bin/infergate-proxy"
[[ -x "$BACKEND_BIN" ]] || { echo "missing $BACKEND_BIN" >&2; exit 2; }
[[ -x "$PROXY_BIN" ]] || { echo "missing $PROXY_BIN" >&2; exit 2; }
[[ "$REQUESTS" =~ ^[1-9][0-9]*$ ]] || { echo "INFERGATE_LOAD_REQUESTS must be positive" >&2; exit 2; }
[[ "$CONCURRENCY" =~ ^[1-9][0-9]*$ ]] || { echo "INFERGATE_LOAD_CONCURRENCY must be positive" >&2; exit 2; }
[[ "$BACKEND_DELAY_MS" =~ ^[0-9]+$ ]] || { echo "INFERGATE_LOAD_BACKEND_DELAY_MS must be non-negative" >&2; exit 2; }
[[ "$BACKEND_CONNECTIONS" =~ ^[1-9][0-9]*$ ]] || { echo "INFERGATE_LOAD_BACKEND_CONNECTIONS must be positive" >&2; exit 2; }

mkdir -p "$OUT"
WORK=$(mktemp -d)
BACKEND_LOG="$WORK/backend.log"
PROXY_LOG="$WORK/proxy.log"
cleanup() {
  if [[ -n "${PROXY_PID:-}" ]]; then kill "$PROXY_PID" 2>/dev/null || true; fi
  if [[ -n "${BACKEND_PID:-}" ]]; then kill "$BACKEND_PID" 2>/dev/null || true; fi
  wait "${PROXY_PID:-}" 2>/dev/null || true
  wait "${BACKEND_PID:-}" 2>/dev/null || true
  cp "$BACKEND_LOG" "$OUT/backend.log" 2>/dev/null || true
  cp "$PROXY_LOG" "$OUT/proxy.log" 2>/dev/null || true
  rm -rf "$WORK"
}
trap cleanup EXIT

"$BACKEND_BIN" "$BACKEND_PORT" "$BACKEND_DELAY_MS" 200 >"$BACKEND_LOG" 2>&1 &
BACKEND_PID=$!
"$PROXY_BIN" "$PROXY_PORT" 127.0.0.1 "$BACKEND_PORT" 262144 1048576 direct - local 127.0.0.1 6379 1000 30000 "$BACKEND_CONNECTIONS" >"$PROXY_LOG" 2>&1 &
PROXY_PID=$!

python3 - "$PROXY_PORT" "$REQUESTS" "$CONCURRENCY" "$OUT" <<'PY'
import concurrent.futures
import http.client
import json
import pathlib
import sys
import time

port = int(sys.argv[1])
requests = int(sys.argv[2])
concurrency = int(sys.argv[3])
out = pathlib.Path(sys.argv[4])

def call(index: int):
    body = json.dumps({
        "model": "load-model",
        "messages": [{"role": "user", "content": f"load-{index}"}],
        "stream": False,
        "max_tokens": 8,
    }, ensure_ascii=False).encode()
    started = time.perf_counter()
    try:
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
        conn.request("POST", "/v1/chat/completions", body,
                     {"Content-Type": "application/json"})
        response = conn.getresponse()
        payload = response.read().decode("utf-8")
        conn.close()
        parsed = json.loads(payload)
        valid = response.status == 200 and bool(parsed.get("choices"))
        return {"index": index, "status": response.status,
                "latency_ms": (time.perf_counter() - started) * 1000.0,
                "valid": valid}
    except Exception as exc:
        return {"index": index, "status": 0,
                "latency_ms": (time.perf_counter() - started) * 1000.0,
                "valid": False, "error": repr(exc)}

deadline = time.time() + 15
while time.time() < deadline:
    try:
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=1)
        conn.request("GET", "/healthz")
        response = conn.getresponse()
        response.read()
        conn.close()
        if response.status == 200:
            break
    except Exception:
        pass
    time.sleep(0.1)
else:
    raise SystemExit("proxy healthz did not become ready within 15s")

started = time.perf_counter()
with concurrent.futures.ThreadPoolExecutor(max_workers=concurrency) as pool:
    results = list(pool.map(call, range(requests)))
elapsed = time.perf_counter() - started
latencies = sorted(item["latency_ms"] for item in results)
ok = sum(1 for item in results if item["valid"])

def percentile(p):
    if not latencies:
        return 0.0
    index = min(len(latencies) - 1, int(round((len(latencies) - 1) * p)))
    return latencies[index]

summary = {
    "requests": requests,
    "concurrency": concurrency,
    "backend_delay_ms": int(__import__("os").environ.get("INFERGATE_LOAD_BACKEND_DELAY_MS", "0")),
    "backend_connections": int(__import__("os").environ.get("INFERGATE_LOAD_BACKEND_CONNECTIONS", "4")),
    "success": ok,
    "failed": requests - ok,
    "elapsed_seconds": elapsed,
    "throughput_rps": requests / elapsed if elapsed else 0.0,
    "latency_ms": {"p50": percentile(0.50), "p95": percentile(0.95),
                   "p99": percentile(0.99)},
}
(out / "requests.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
(out / "summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
print("INFERGATE_LOAD", json.dumps(summary, sort_keys=True))
if ok != requests:
    raise SystemExit(1)
PY

echo "INFERGATE_LOAD_OK requests=$REQUESTS concurrency=$CONCURRENCY out=$OUT"
