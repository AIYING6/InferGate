#!/usr/bin/env bash
set -euo pipefail

BACKEND_BIN=${1:?缺少 infer-mock-backend 路径}
PROXY_BIN=${2:?缺少 infergate-proxy 路径}
BACKEND_PORT=${3:-19001}
PROXY_PORT=${4:-18080}

WORK_DIR=$(mktemp -d)
BACKEND_LOG="$WORK_DIR/backend.log"
PROXY_LOG="$WORK_DIR/proxy.log"

cleanup() {
    if [[ -n "${PROXY_PID:-}" ]]; then kill "$PROXY_PID" 2>/dev/null || true; fi
    if [[ -n "${BACKEND_PID:-}" ]]; then kill "$BACKEND_PID" 2>/dev/null || true; fi
    wait "${PROXY_PID:-}" 2>/dev/null || true
    wait "${BACKEND_PID:-}" 2>/dev/null || true
    rm -rf "$WORK_DIR"
}
trap cleanup EXIT

"$BACKEND_BIN" "$BACKEND_PORT" 10 200 >"$BACKEND_LOG" 2>&1 &
BACKEND_PID=$!
sleep 0.4
"$PROXY_BIN" "$PROXY_PORT" 127.0.0.1 "$BACKEND_PORT" >"$PROXY_LOG" 2>&1 &
PROXY_PID=$!
sleep 0.8

python3 - "$PROXY_PORT" <<'PY'
import http.client
import json
import sys

port = int(sys.argv[1])

def request(method, path, body=None, headers=None):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    if isinstance(body, str):
        body = body.encode("utf-8")
    conn.request(method, path, body=body, headers=headers or {})
    response = conn.getresponse()
    payload = response.read().decode("utf-8")
    result = response.status, dict(response.getheaders()), payload
    conn.close()
    return result

status, headers, payload = request("GET", "/healthz")
assert status == 200, (status, payload)
assert json.loads(payload)["status"] == "ok"

body = json.dumps({
    "model": "demo-model",
    "messages": [{"role": "user", "content": "你好，InferGate"}],
    "stream": False,
    "max_tokens": 64
}, ensure_ascii=False)
status, headers, payload = request(
    "POST", "/v1/chat/completions", body,
    {"Content-Type": "application/json"})
assert status == 200, (status, payload)
parsed = json.loads(payload)
assert parsed["model"] == "demo-model"
assert "Mock reply" in parsed["choices"][0]["message"]["content"]
assert headers.get("x-request-id", "").startswith("req_")
print("普通非流式转发成功:", parsed["choices"][0]["message"]["content"])

status, headers, payload = request(
    "POST", "/v1/chat/completions", "{bad-json",
    {"Content-Type": "application/json"})
assert status == 400, (status, payload)
assert json.loads(payload)["error"]["type"] == "invalid_request_error"
print("非法 JSON 错误响应正确")

status, headers, payload = request("GET", "/missing")
assert status == 404, (status, payload)
print("未知路径错误响应正确")

status, headers, payload = request("GET", "/metrics")
assert status == 200, (status, payload)
assert headers.get("content-type", "").startswith("text/plain")
assert "infergate_requests_total " in payload
assert "infergate_requests_rejected_total " in payload
assert "infergate_backend_pool_cache_entries " in payload
print("Prometheus metrics endpoint is available")

# Non-streaming completions must report TTFT too. The buffered path writes the
# whole body in one shot, so that single write is the "first token" boundary;
# the scheduler's ewma_ttft_ms depends on it. Regression guard for the gap
# where markFirstTokenWritten() only ran on the SSE path and stream=false
# traffic left every backend at its seeded TTFT.
ttft_count_line = next(
    (line for line in payload.splitlines()
     if line.startswith("infergate_ttft_milliseconds_count ")), None)
assert ttft_count_line is not None, "TTFT histogram missing from /metrics"
ttft_count = int(ttft_count_line.split()[-1])
assert ttft_count >= 1, (
    f"non-streaming completion did not record a TTFT observation: count={ttft_count}")
print(f"Non-streaming completion recorded TTFT (count={ttft_count})")
PY

echo "InferGate 第六阶段普通非流式集成演示成功。"
