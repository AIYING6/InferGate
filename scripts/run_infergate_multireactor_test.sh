#!/usr/bin/env bash
set -euo pipefail

BACKEND_BIN=${1:?missing infer-mock-backend}
PROXY_BIN=${2:?missing infergate-proxy}
BACKEND_PORT=${3:-19501}
PROXY_PORT=${4:-18501}
REQUESTS=${REQUESTS:-128}
CONCURRENCY=${CONCURRENCY:-16}

WORK_DIR=$(mktemp -d)
cleanup() {
    [[ -n "${PROXY_PID:-}" ]] && kill "$PROXY_PID" 2>/dev/null || true
    [[ -n "${BACKEND_PID:-}" ]] && kill "$BACKEND_PID" 2>/dev/null || true
    wait "${PROXY_PID:-}" 2>/dev/null || true
    wait "${BACKEND_PID:-}" 2>/dev/null || true
    rm -rf "$WORK_DIR"
}
trap cleanup EXIT

"$BACKEND_BIN" "$BACKEND_PORT" 10 200 >"$WORK_DIR/backend.log" 2>&1 &
BACKEND_PID=$!
sleep 0.3
INFERGATE_FRONTEND_IO_THREADS=4 INFERGATE_BACKEND_IO_THREADS=2 \
    "$PROXY_BIN" "$PROXY_PORT" 127.0.0.1 "$BACKEND_PORT" \
    >"$WORK_DIR/proxy.log" 2>&1 &
PROXY_PID=$!
sleep 0.7

python3 - "$PROXY_PORT" "$REQUESTS" "$CONCURRENCY" <<'PY'
import concurrent.futures
import http.client
import json
import sys

port = int(sys.argv[1])
requests = int(sys.argv[2])
concurrency = int(sys.argv[3])
body = json.dumps({
    "model": "demo-model",
    "messages": [{"role": "user", "content": "multi-reactor"}],
    "stream": False,
    "max_tokens": 32,
})

def one(i):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    try:
        conn.request("POST", "/v1/chat/completions", body=body,
                     headers={"Content-Type": "application/json"})
        resp = conn.getresponse()
        payload = resp.read().decode("utf-8")
        if resp.status != 200:
            return False, f"status={resp.status} payload={payload[:120]}"
        parsed = json.loads(payload)
        ok = parsed.get("model") == "demo-model" and parsed.get("choices")
        return bool(ok), ""
    except Exception as exc:
        return False, repr(exc)
    finally:
        conn.close()

failures = []
with concurrent.futures.ThreadPoolExecutor(max_workers=concurrency) as pool:
    for idx, (ok, error) in enumerate(pool.map(one, range(requests))):
        if not ok:
            failures.append((idx, error))

if failures:
    raise SystemExit(f"multireactor failures={len(failures)} first={failures[:3]}")
print(f"INFERGATE_MULTIREACTOR_PASS requests={requests} concurrency={concurrency}")
PY
