#!/usr/bin/env bash
set -euo pipefail

BACKEND_BIN=${1:?缺少 infer-mock-backend 路径}
SCHEDULER_BIN=${2:?缺少 infer-scheduler 路径}
PROXY_BIN=${3:?缺少 infergate-proxy 路径}
BACKEND_PORT=${4:-19411}
SCHEDULER_PORT=${5:-19412}
PROXY_PORT=${6:-18411}

WORK_DIR=$(mktemp -d)
CONFIG="$WORK_DIR/backends.json"
BACKEND_LOG="$WORK_DIR/backend.log"
SCHEDULER_LOG="$WORK_DIR/scheduler.log"
PROXY_LOG="$WORK_DIR/proxy.log"
BACKEND_PID=''; SCHEDULER_PID=''; PROXY_PID=''
cleanup() {
    for pid in "$PROXY_PID" "$SCHEDULER_PID" "$BACKEND_PID"; do
        [[ -n "$pid" ]] && kill "$pid" 2>/dev/null || true
    done
    for pid in "$PROXY_PID" "$SCHEDULER_PID" "$BACKEND_PID"; do
        [[ -n "$pid" ]] && wait "$pid" 2>/dev/null || true
    done
    rm -rf "$WORK_DIR"
}
trap cleanup EXIT

cat >"$CONFIG" <<JSON
{
  "lease_ttl_ms": 2000,
  "backends": [{
    "backend_id": "rejecting-backend",
    "host": "127.0.0.1",
    "port": $BACKEND_PORT,
    "models": ["demo-model"],
    "capacity": 1,
    "ewma_ttft_ms": 10,
    "lifecycle": "Ready",
    "health": "Healthy",
    "circuit": "Closed"
  }]
}
JSON

# forced_status=500：Scheduler 能正常 pick/lease，但 Backend 明确拒绝请求。
"$BACKEND_BIN" "$BACKEND_PORT" 0 500 20 10 1 0 0 rejecting-backend >"$BACKEND_LOG" 2>&1 & BACKEND_PID=$!
sleep 0.2
"$SCHEDULER_BIN" "$SCHEDULER_PORT" "$CONFIG" >"$SCHEDULER_LOG" 2>&1 & SCHEDULER_PID=$!
sleep 0.4
INFERGATE_ACCESS_LOG=console "$PROXY_BIN" "$PROXY_PORT" 127.0.0.1 "$SCHEDULER_PORT" 262144 1048576 scheduler >"$PROXY_LOG" 2>&1 & PROXY_PID=$!
for _ in $(seq 1 80); do
    if curl -fsS "http://127.0.0.1:${PROXY_PORT}/healthz" >/dev/null 2>&1; then break; fi
    sleep 0.05
done
sleep 1.3

BODY='{"model":"demo-model","messages":[{"role":"user","content":"retry-after-backend-reject"}],"stream":false}'
request_once() {
    curl -sS --max-time 8 -o "$1" -w '%{http_code}' \
        -H 'Content-Type: application/json' \
        -H 'Idempotency-Key: scheduler-failure-key' \
        -d "$BODY" "http://127.0.0.1:${PROXY_PORT}/v1/chat/completions"
}

code1=$(request_once "$WORK_DIR/first.json")
code2=$(request_once "$WORK_DIR/second.json")
# 两次都必须走 Scheduler + Backend。Backend 的 500 必须**原样透传**给客户端
# （而不是折叠成网关自生成的 502），这样客户端能区分"模型/后端出错"与"网关不可达"。
# 修复前：第二次会被残留 RUNNING 幂等项拦成 409；且 500 被错误映射为 502。
[[ "$code1" == 500 ]]
[[ "$code2" == 500 ]]
if grep -q 'idempotency_in_progress' "$WORK_DIR/second.json"; then
    echo '第二次重试被残留 RUNNING 幂等记录错误阻断' >&2
    cat "$WORK_DIR/second.json" >&2
    exit 1
fi
# 透传的 body 必须是 Backend 的原始错误 JSON，而非网关的 backend_error 包装。
if grep -q '"code":"backend_rejected"' "$WORK_DIR/first.json"; then
    echo 'Backend 500 被网关改写为 backend_rejected，而非原样透传' >&2
    cat "$WORK_DIR/first.json" >&2
    exit 1
fi

echo "SCHEDULER_IDEMPOTENCY_FAILURE_RETRY_OK first=$code1 second=$code2"
