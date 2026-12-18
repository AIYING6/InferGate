#!/usr/bin/env bash
set -euo pipefail

BACKEND_BIN=${1:?missing infer-mock-backend path}
PROXY_BIN=${2:?missing infergate-proxy path}
BACKEND_PORT=${3:-19005}
PROXY_PORT=${4:-18084}
WORK_DIR=$(mktemp -d)
BACKEND_LOG="$WORK_DIR/backend.log"
PROXY_LOG="$WORK_DIR/proxy.log"

cleanup() {
  [[ -n "${PROXY_PID:-}" ]] && kill "$PROXY_PID" 2>/dev/null || true
  [[ -n "${BACKEND_PID:-}" ]] && kill "$BACKEND_PID" 2>/dev/null || true
  wait "${PROXY_PID:-}" 2>/dev/null || true
  wait "${BACKEND_PID:-}" 2>/dev/null || true
  rm -rf "$WORK_DIR"
}
trap cleanup EXIT

# Backend 故意 250 ms 后才返回；Proxy 的单请求 deadline 设置为 50 ms。
"$BACKEND_BIN" "$BACKEND_PORT" 250 200 >"$BACKEND_LOG" 2>&1 &
BACKEND_PID=$!
INFERGATE_ACCESS_LOG=console "$PROXY_BIN" "$PROXY_PORT" 127.0.0.1 "$BACKEND_PORT" \
  262144 1048576 direct - local 127.0.0.1 6379 0 50 >"$PROXY_LOG" 2>&1 &
PROXY_PID=$!

python3 - "$PROXY_PORT" <<'PY'
import http.client
import json
import sys
import time

port = int(sys.argv[1])
deadline = time.time() + 10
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
    time.sleep(0.05)
else:
    raise SystemExit("proxy healthz did not become ready")

body = json.dumps({"model":"demo-model","messages":[{"role":"user","content":"timeout"}],"stream":False})
started = time.monotonic()
conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
conn.request("POST", "/v1/chat/completions", body=body,
             headers={"Content-Type":"application/json"})
response = conn.getresponse()
payload = response.read().decode("utf-8")
elapsed_ms = (time.monotonic() - started) * 1000.0
conn.close()
parsed = json.loads(payload)
assert response.status == 504, (response.status, payload)
assert parsed["error"]["code"] == "backend_timeout", payload
assert elapsed_ms < 200.0, elapsed_ms
print(f"BACKEND_TIMEOUT_OK status={response.status} elapsed_ms={elapsed_ms:.1f}")
PY

grep -q 'backend_timeout=true' "$PROXY_LOG"
echo "InferGate backend deadline integration demo passed."
