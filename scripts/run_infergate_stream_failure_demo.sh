#!/usr/bin/env bash
set -euo pipefail

BACKEND_BIN=${1:?缺少 infer-mock-backend 路径}
PROXY_BIN=${2:?缺少 infergate-proxy 路径}
BACKEND_PORT=${3:-19003}
PROXY_PORT=${4:-18082}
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

"$BACKEND_BIN" "$BACKEND_PORT" 0 200 30 30 10 0 2 \
    >"$BACKEND_LOG" 2>&1 &
BACKEND_PID=$!
sleep 0.4
INFERGATE_ACCESS_LOG=console "$PROXY_BIN" "$PROXY_PORT" 127.0.0.1 "$BACKEND_PORT" \
    >"$PROXY_LOG" 2>&1 &
PROXY_PID=$!
sleep 0.8

python3 - "$PROXY_PORT" <<'PY'
import http.client
import json
import sys

port = int(sys.argv[1])
body = json.dumps({
    "model": "demo-model",
    "messages": [{"role": "user", "content": "fail-stream"}],
    "stream": True
})
conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
conn.request("POST", "/v1/chat/completions", body=body,
             headers={"Content-Type": "application/json"})
response = conn.getresponse()
assert response.status == 200
payloads = []
while True:
    raw = response.readline()
    if not raw:
        break
    line = raw.decode("utf-8").rstrip("\r\n")
    if line.startswith("data: "):
        payloads.append(line[6:])
        if line[6:] == "[DONE]":
            break
try:
    response.read()
except Exception:
    pass
conn.close()
assert any("backend_stream_interrupted" in item for item in payloads), payloads
assert payloads[-1] == "[DONE]", payloads
print("Backend 中途断流已转换为 SSE 错误事件并正常结束客户端流")
PY

sleep 0.4
grep -q 'STREAM_FORCED_DISCONNECT' "$BACKEND_LOG"
grep -q 'state=FAILED' "$PROXY_LOG"
echo "InferGate 第七阶段中途断流处理演示成功。"
