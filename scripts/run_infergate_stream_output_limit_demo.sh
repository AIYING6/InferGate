#!/usr/bin/env bash
set -euo pipefail

BACKEND_BIN=${1:?缺少 infer-mock-backend 路径}
PROXY_BIN=${2:?缺少 infergate-proxy 路径}
BACKEND_PORT=${3:-19004}
PROXY_PORT=${4:-18083}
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

# 每个事件 32 KiB，而 Proxy 流式输出硬上限为 8 KiB，用于确定性验证保护路径。
"$BACKEND_BIN" "$BACKEND_PORT" 0 200 20 50 20 32768 0 \
    >"$BACKEND_LOG" 2>&1 &
BACKEND_PID=$!
sleep 0.4
INFERGATE_ACCESS_LOG=console "$PROXY_BIN" "$PROXY_PORT" 127.0.0.1 "$BACKEND_PORT" 4096 8192 \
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
    "messages": [{"role": "user", "content": "large-event"}],
    "stream": True
})
conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
conn.request("POST", "/v1/chat/completions", body=body,
             headers={"Content-Type": "application/json"})
response = conn.getresponse()
assert response.status == 200
try:
    response.read()
except Exception:
    pass
conn.close()
print("超出流式输出硬上限的事件已触发连接保护")
PY

wait_for_pattern() {
    local pattern=$1
    local file=$2
    for _ in $(seq 1 50); do
        if grep -q "$pattern" "$file"; then
            return 0
        fi
        sleep 0.1
    done
    echo "等待日志超时: $pattern" >&2
    cat "$file" >&2
    return 1
}

wait_for_pattern 'error=slow_client' "$PROXY_LOG"
wait_for_pattern 'STREAM_CANCELLED' "$BACKEND_LOG"
echo "InferGate 第七阶段流式输出硬上限演示成功。"
