#!/usr/bin/env bash
set -euo pipefail

BACKEND_BIN=${1:?缺少 infer-mock-backend 路径}
PROXY_BIN=${2:?缺少 infergate-proxy 路径}
BACKEND_PORT=${3:-19002}
PROXY_PORT=${4:-18081}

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

"$BACKEND_BIN" "$BACKEND_PORT" 5 200 80 60 12 0 0 \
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
import socket
import sys
import time

port = int(sys.argv[1])

body = json.dumps({
    "model": "demo-model",
    "messages": [{"role": "user", "content": "你好，SSE"}],
    "stream": True,
    "stream_options": {"include_usage": True}
}, ensure_ascii=False)

conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
started = time.monotonic()
conn.request("POST", "/v1/chat/completions", body=body.encode("utf-8"),
             headers={"Content-Type": "application/json"})
response = conn.getresponse()
assert response.status == 200, response.status
headers = dict(response.getheaders())
assert headers.get("content-type", "").startswith("text/event-stream")
assert headers.get("x-request-id", "").startswith("req_")

data_events = []
first_event_elapsed = None
while True:
    raw = response.readline()
    if not raw:
        break
    line = raw.decode("utf-8").rstrip("\r\n")
    if not line.startswith("data: "):
        continue
    payload = line[6:]
    if first_event_elapsed is None:
        first_event_elapsed = time.monotonic() - started
    data_events.append(payload)
    if payload == "[DONE]":
        break
response.read()
conn.close()

assert first_event_elapsed is not None
assert first_event_elapsed >= 0.04, first_event_elapsed
assert data_events[-1] == "[DONE]"
assert any('"chat.completion.chunk"' in item for item in data_events)
assert any('"usage"' in item for item in data_events)
assert len(data_events) >= 5
print(f"SSE 增量转发成功: events={len(data_events)}, first_event_ms={first_event_elapsed * 1000:.1f}")

# 客户端读取第一个事件后立即断开，验证 Proxy 会取消 Backend 流。
cancel_body = json.dumps({
    "model": "demo-model",
    "messages": [{"role": "user", "content": "cancel-me"}],
    "stream": True
}).encode("utf-8")
request = (
    f"POST /v1/chat/completions HTTP/1.1\r\n"
    f"Host: 127.0.0.1:{port}\r\n"
    "Content-Type: application/json\r\n"
    f"Content-Length: {len(cancel_body)}\r\n"
    "Connection: keep-alive\r\n\r\n"
).encode("ascii") + cancel_body
sock = socket.create_connection(("127.0.0.1", port), timeout=5)
sock.sendall(request)
received = b""
deadline = time.monotonic() + 3
while b"data: " not in received and time.monotonic() < deadline:
    received += sock.recv(4096)
assert b"data: " in received
sock.close()
print("客户端首事件后主动断开已执行")
PY

sleep 1.2
if ! grep -q 'STREAM_CANCELLED' "$BACKEND_LOG"; then
    echo "未观察到 Mock Backend 取消日志" >&2
    cat "$BACKEND_LOG" >&2
    exit 1
fi
if ! grep -q 'state=CANCELLED' "$PROXY_LOG"; then
    echo "未观察到 Proxy 请求取消日志" >&2
    cat "$PROXY_LOG" >&2
    exit 1
fi

python3 - "$PROXY_PORT" <<'PY2'
import http.client
import json
import sys

port = int(sys.argv[1])
body = json.dumps({
    "model": "demo-model",
    "messages": [{"role": "user", "content": "reconnect-after-cancel"}],
    "stream": False
})
conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
conn.request("POST", "/v1/chat/completions", body=body,
             headers={"Content-Type": "application/json"})
response = conn.getresponse()
payload = response.read().decode("utf-8")
assert response.status == 200, (response.status, payload)
assert "reconnect-after-cancel" in payload
conn.close()
print("取消关闭 Backend 连接后自动重连成功")
PY2

echo "InferGate 第七阶段 SSE 与取消传播集成演示成功。"
