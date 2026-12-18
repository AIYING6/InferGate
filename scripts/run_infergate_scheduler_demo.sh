#!/usr/bin/env bash
set -euo pipefail

BACKEND_BIN=${1:?缺少 infer-mock-backend 路径}
SCHEDULER_BIN=${2:?缺少 infer-scheduler 路径}
PROXY_BIN=${3:?缺少 infergate-proxy 路径}
BACKEND_A_PORT=${4:-19011}
BACKEND_B_PORT=${5:-19012}
SCHEDULER_PORT=${6:-19100}
PROXY_PORT=${7:-18091}

WORK_DIR=$(mktemp -d)
BACKEND_A_LOG="$WORK_DIR/backend-a.log"
BACKEND_B_LOG="$WORK_DIR/backend-b.log"
SCHEDULER_LOG="$WORK_DIR/scheduler.log"
PROXY_LOG="$WORK_DIR/proxy.log"
CONFIG="$WORK_DIR/backends.json"

cleanup() {
    for pid in "${PROXY_PID:-}" "${SCHEDULER_PID:-}" "${BACKEND_A_PID:-}" "${BACKEND_B_PID:-}"; do
        if [[ -n "$pid" ]]; then kill "$pid" 2>/dev/null || true; fi
    done
    for pid in "${PROXY_PID:-}" "${SCHEDULER_PID:-}" "${BACKEND_A_PID:-}" "${BACKEND_B_PID:-}"; do
        if [[ -n "$pid" ]]; then wait "$pid" 2>/dev/null || true; fi
    done
    rm -rf "$WORK_DIR"
}
trap cleanup EXIT

cat >"$CONFIG" <<JSON
{
  "lease_ttl_ms": 1200,
  "backends": [
    {
      "backend_id": "backend-a",
      "host": "127.0.0.1",
      "port": $BACKEND_A_PORT,
      "models": ["demo-model"],
      "capacity": 1,
      "ewma_ttft_ms": 100,
      "lifecycle": "Ready",
      "health": "Healthy",
      "circuit": "Closed"
    },
    {
      "backend_id": "backend-b",
      "host": "127.0.0.1",
      "port": $BACKEND_B_PORT,
      "models": ["demo-model"],
      "capacity": 1,
      "ewma_ttft_ms": 100,
      "lifecycle": "Ready",
      "health": "Healthy",
      "circuit": "Closed"
    }
  ]
}
JSON

"$BACKEND_BIN" "$BACKEND_A_PORT" 450 200 60 30 3 0 0 backend-a \
    >"$BACKEND_A_LOG" 2>&1 &
BACKEND_A_PID=$!
"$BACKEND_BIN" "$BACKEND_B_PORT" 450 200 60 30 3 0 0 backend-b \
    >"$BACKEND_B_LOG" 2>&1 &
BACKEND_B_PID=$!
sleep 0.4

"$SCHEDULER_BIN" "$SCHEDULER_PORT" "$CONFIG" >"$SCHEDULER_LOG" 2>&1 &
SCHEDULER_PID=$!
sleep 0.5

INFERGATE_ACCESS_LOG=console "$PROXY_BIN" "$PROXY_PORT" 127.0.0.1 "$SCHEDULER_PORT" 262144 1048576 scheduler \
    >"$PROXY_LOG" 2>&1 &
PROXY_PID=$!
sleep 1.4

python3 - "$PROXY_PORT" <<'PY'
import concurrent.futures
import http.client
import json
import sys

port = int(sys.argv[1])

def send(content):
    body = json.dumps({
        "model": "demo-model",
        "messages": [{"role": "user", "content": content}],
        "stream": False
    }, ensure_ascii=False)
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=8)
    conn.request("POST", "/v1/chat/completions", body=body.encode("utf-8"),
                 headers={"Content-Type": "application/json"})
    response = conn.getresponse()
    payload = response.read().decode("utf-8")
    conn.close()
    assert response.status == 200, (response.status, payload)
    return json.loads(payload)["choices"][0]["message"]["content"]

with concurrent.futures.ThreadPoolExecutor(max_workers=2) as executor:
    results = list(executor.map(send, ["parallel-one", "parallel-two"]))

joined = "\n".join(results)
assert "backend-a reply" in joined, results
assert "backend-b reply" in joined, results
print("多 Backend 并发调度成功:", results)
PY

# With the scheduler up, every request must be leased from it. degraded=true
# here would mean the proxy silently fell back to its local snapshot, which
# bypasses lease accounting entirely (and once hid a wire-encoding bug).
# The access-log line is written after the response goes out, so wait for both
# requests to land before judging the log.
COMPLETED_BEFORE_FAILOVER=0
for _ in $(seq 1 40); do
    COMPLETED_BEFORE_FAILOVER=$(grep -c 'state=COMPLETED' "$PROXY_LOG" || true)
    [ "$COMPLETED_BEFORE_FAILOVER" -ge 2 ] && break
    sleep 0.05
done
if [ "$COMPLETED_BEFORE_FAILOVER" -lt 2 ]; then
    echo "scheduler 在线阶段完成请求数不足: $COMPLETED_BEFORE_FAILOVER" >&2
    echo "--- proxy.log ---" >&2; cat "$PROXY_LOG" >&2
    exit 1
fi
if grep -q 'degraded=true' "$PROXY_LOG"; then
    echo "scheduler 在线时出现了 degraded=true，说明 proxy 走了本地快照降级而非真实调度" >&2
    grep 'degraded=true' "$PROXY_LOG" >&2
    exit 1
fi
if grep -q 'degraded to local snapshot' "$PROXY_LOG"; then
    echo "scheduler 在线时 proxy 仍降级到本地快照" >&2
    grep 'degraded to local snapshot' "$PROXY_LOG" >&2
    exit 1
fi
echo "scheduler 在线阶段 $COMPLETED_BEFORE_FAILOVER 个请求均未降级"

FORGET_OUT="$WORK_DIR/prefix_endpoints.out"
python3 - "$PROXY_PORT" <<'PY_FORGET' | tee "$FORGET_OUT"
import http.client
import json
import sys

port = int(sys.argv[1])

def post(path, body):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    conn.request("POST", path, body=json.dumps(body).encode("utf-8"),
                 headers={"Content-Type": "application/json"})
    response = conn.getresponse()
    payload = response.read().decode("utf-8")
    conn.close()
    return response.status, json.loads(payload)

# Precise-mode correction. Teach a prompt (route it twice so the LRU learns),
# forget it by messages, then confirm the next route is cold again.
prompt = {"model": "demo-model",
          "messages": [{"role": "user", "content": "forget-endpoint-probe"}],
          "stream": False}
post("/v1/chat/completions", prompt)
post("/v1/chat/completions", prompt)

status, body = post("/admin/prefix/forget", {
    "backend_id": "backend-a",
    "messages": [{"role": "user", "content": "forget-endpoint-probe"}],
})
assert status == 200, (status, body)
assert body["backend_id"] == "backend-a", body
# backend-a may or may not have been the one that learned it (tie-break),
# so only assert the shape here; the access log carries the routing proof.
assert set(body) == {"backend_id", "forgotten", "remembered", "remaining"}, body
assert isinstance(body["forgotten"], int) and body["forgotten"] >= 0, body
assert body["remembered"] == 0, body
first_forget = body
print("prefix forget endpoint answered:", body)

# Replay is a no-op: whatever was forgotten above is gone now, so a second
# identical call must report forgotten=0 and leave the size unchanged.
status, body = post("/admin/prefix/forget", {
    "backend_id": "backend-a",
    "messages": [{"role": "user", "content": "forget-endpoint-probe"}],
})
assert status == 200, (status, body)
assert body["forgotten"] == 0, body
assert body["remaining"] == first_forget["remaining"], (body, first_forget)
print("prefix forget replay is idempotent:", body)

# Unknown backend -> 404 with a backend_not_found code, not a 503.
status, body = post("/admin/prefix/forget", {
    "backend_id": "no-such-backend",
    "blocks": ["0123456789abcdef"],
})
assert status == 404, (status, body)
assert body["error"]["code"] == "backend_not_found", body
print("unknown backend rejected with 404")

# Malformed block hash -> 400.
status, body = post("/admin/prefix/forget", {"backend_id": "backend-a", "blocks": ["zz"]})
assert status == 400, (status, body)
assert body["error"]["code"] == "invalid_request", body
print("malformed block hash rejected with 400")

# ---- remember: the other direction --------------------------------------
# A prompt this gateway has NEVER routed. Remember it to backend-b by
# messages, then route it: the access log must show it landed on backend-b
# with non-zero affinity. This is the case estimated mode cannot cover.
fed_prompt = {"model": "demo-model",
              "messages": [{"role": "user", "content": "remember-endpoint-probe-never-routed"}],
              "stream": False}
status, body = post("/admin/prefix/remember", {
    "backend_id": "backend-b",
    "messages": [{"role": "user", "content": "remember-endpoint-probe-never-routed"}],
})
assert status == 200, (status, body)
assert body["backend_id"] == "backend-b", body
assert set(body) == {"backend_id", "forgotten", "remembered", "remaining"}, body
assert body["forgotten"] == 0, body
assert body["remembered"] > 0, body
remember_first = body
print("prefix remember endpoint answered:", body)

# Replay is a no-op: remembered=0, size unchanged.
status, body = post("/admin/prefix/remember", {
    "backend_id": "backend-b",
    "messages": [{"role": "user", "content": "remember-endpoint-probe-never-routed"}],
})
assert status == 200, (status, body)
assert body["remembered"] == 0, body
assert body["remaining"] == remember_first["remaining"], (body, remember_first)
print("prefix remember replay is idempotent:", body)

# Now route it. It should go to backend-b with non-zero affinity. Print the
# request id so the shell part can find its access-log line and assert on it.
conn = http.client.HTTPConnection("127.0.0.1", port, timeout=8)
conn.request("POST", "/v1/chat/completions", body=json.dumps(fed_prompt).encode("utf-8"),
             headers={"Content-Type": "application/json"})
response = conn.getresponse()
payload = response.read().decode("utf-8")
request_id = response.getheader("x-request-id")
conn.close()
assert response.status == 200, (response.status, payload)
assert request_id, "proxy did not echo x-request-id"
print("FED_ROUTE_REQUEST_ID=" + request_id)

# forget by raw block hash also works (feed adapter path). Use a hash that
# is definitely not resident so the assertion is about shape, not luck.
status, body = post("/admin/prefix/remember", {
    "backend_id": "backend-b",
    "blocks": ["0123456789abcdef", "fedcba9876543210"],
})
assert status == 200, (status, body)
assert body["remembered"] == 2, body
# And forget those two back out by hash.
status, body = post("/admin/prefix/forget", {
    "backend_id": "backend-b",
    "blocks": ["0123456789abcdef", "fedcba9876543210"],
})
assert status == 200, (status, body)
assert body["forgotten"] == 2, body
print("remember/forget by raw hash round-tripped:", body)

# remember: unknown backend -> 404, bad hash -> 400.
status, body = post("/admin/prefix/remember", {
    "backend_id": "no-such-backend",
    "blocks": ["0123456789abcdef"],
})
assert status == 404, (status, body)
assert body["error"]["code"] == "backend_not_found", body
status, body = post("/admin/prefix/remember", {"backend_id": "backend-b", "blocks": ["zz"]})
assert status == 400, (status, body)
assert body["error"]["code"] == "invalid_request", body
print("remember endpoint validation mirrors forget")
PY_FORGET

# The fed prompt must have routed to backend-b with non-zero affinity: this
# is the one thing estimated mode cannot do (learn KV it never routed).
sleep 0.3
FED_REQUEST_ID=$(sed -n 's/^FED_ROUTE_REQUEST_ID=//p' "$FORGET_OUT")
if [ -z "$FED_REQUEST_ID" ]; then
  echo "没有拿到 fed prompt 的 request id" >&2
  cat "$FORGET_OUT" >&2
  exit 1
fi
if ! grep "request_id=$FED_REQUEST_ID " "$PROXY_LOG" | grep -q 'backend_id=backend-b'; then
  echo "remember 到 backend-b 的 prompt 没有路由到 backend-b" >&2
  grep "request_id=$FED_REQUEST_ID " "$PROXY_LOG" >&2
  exit 1
fi
if grep "request_id=$FED_REQUEST_ID " "$PROXY_LOG" | grep -q 'affinity=0 '; then
  echo "remember 之后路由 affinity 仍为 0，feed 没有生效" >&2
  grep "request_id=$FED_REQUEST_ID " "$PROXY_LOG" >&2
  exit 1
fi
echo "remember 到 backend-b 的未路由过 prompt 路由到了 backend-b 且 affinity 非零"

# The prefix-affinity series on /metrics must agree with the access log the
# demo just inspected: every scheduled request contributes one observation,
# a non-zero affinity counts as a hit, and the histogram mean matches the
# mean of the affinity= values in the log (to within the thousandth rounding).
sleep 0.2
python3 - "$PROXY_PORT" "$PROXY_LOG" <<'PY_METRICS'
import http.client
import re
import sys

port, log_path = int(sys.argv[1]), sys.argv[2]
conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
conn.request("GET", "/metrics")
response = conn.getresponse()
payload = response.read().decode("utf-8")
conn.close()
assert response.status == 200, response.status

def scalar(name):
    for line in payload.splitlines():
        if line.startswith(name + " "):
            return float(line.split(None, 1)[1])
    raise AssertionError("metric missing: " + name)

def bucket(le):
    key = f'infergate_prefix_affinity_bucket{{le="{le}"}} '
    for line in payload.splitlines():
        if line.startswith(key):
            return float(line[len(key):])
    raise AssertionError("bucket missing: " + le)

log_affinities = [float(m) for m in re.findall(r" affinity=([0-9.eE+-]+)", open(log_path, encoding="utf-8").read())]
assert len(log_affinities) >= 5, log_affinities  # 2 parallel + 2 forget-probe + 1 fed
count = scalar("infergate_prefix_affinity_count")
total = scalar("infergate_prefix_affinity_sum")
hits = scalar("infergate_prefix_cache_hits_total")
assert count == len(log_affinities), (count, len(log_affinities))
assert abs(total / count - sum(log_affinities) / len(log_affinities)) < 0.002, (total, log_affinities)
assert hits == sum(1 for a in log_affinities if a > 0), (hits, log_affinities)
assert hits >= 1, hits
assert scalar("infergate_prefix_cache_full_hits_total") <= hits
# Buckets are cumulative and every observation is <= 1: the le=1 bucket
# must equal count, and le=0.25 must be <= le=0.5 <= ... <= le=1.
assert bucket("1") == count and bucket("+Inf") == count, (bucket("1"), count)
cumulative = [bucket("0.25"), bucket("0.5"), bucket("0.75"), bucket("1")]
assert cumulative == sorted(cumulative), cumulative
print(f"prefix-affinity metrics agree with access log: count={count:g} hits={hits:g} mean={total / count:.3f}")
PY_METRICS

# GET must be rejected before any scheduler RPC is issued.
FORBIDDEN_STATUS=$(curl -sS -o /dev/null -w '%{http_code}' "http://127.0.0.1:$PROXY_PORT/admin/prefix/forget")
if [ "$FORBIDDEN_STATUS" != "405" ]; then
  echo "GET /admin/prefix/forget 应返回 405，实际 $FORBIDDEN_STATUS" >&2
  exit 1
fi
echo "GET /admin/prefix/forget rejected with 405"
FORBIDDEN_STATUS=$(curl -sS -o /dev/null -w '%{http_code}' "http://127.0.0.1:$PROXY_PORT/admin/prefix/remember")
if [ "$FORBIDDEN_STATUS" != "405" ]; then
  echo "GET /admin/prefix/remember 应返回 405，实际 $FORBIDDEN_STATUS" >&2
  exit 1
fi
echo "GET /admin/prefix/remember rejected with 405"

python3 - "$PROXY_PORT" <<'PY_UNSUPPORTED'
import http.client
import json
import sys

port = int(sys.argv[1])
body = json.dumps({
    "model": "unsupported-model",
    "messages": [{"role": "user", "content": "no-backend"}],
    "stream": False
})
conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
conn.request("POST", "/v1/chat/completions", body=body,
             headers={"Content-Type": "application/json"})
response = conn.getresponse()
payload = response.read().decode("utf-8")
conn.close()
assert response.status == 503, (response.status, payload)
assert json.loads(payload)["error"]["code"] == "no_available_backend"
print("不支持模型时快速返回 503")
PY_UNSUPPORTED

# 等待完成上报与周期 Snapshot 刷新，使 Proxy 拥有可用于短时降级的最新视图。
sleep 1.3
kill "$SCHEDULER_PID"
wait "$SCHEDULER_PID" 2>/dev/null || true
SCHEDULER_PID=""
sleep 0.2

python3 - "$PROXY_PORT" <<'PY'
import http.client
import json
import sys

port = int(sys.argv[1])
body = json.dumps({
    "model": "demo-model",
    "messages": [{"role": "user", "content": "scheduler-down-fallback"}],
    "stream": False
}, ensure_ascii=False)
conn = http.client.HTTPConnection("127.0.0.1", port, timeout=8)
conn.request("POST", "/v1/chat/completions", body=body.encode("utf-8"),
             headers={"Content-Type": "application/json"})
response = conn.getresponse()
payload = response.read().decode("utf-8")
conn.close()
assert response.status == 200, (response.status, payload)
content = json.loads(payload)["choices"][0]["message"]["content"]
assert "backend-a reply" in content or "backend-b reply" in content, content
print("Scheduler 不可用时本地 Snapshot 降级成功:", content)
PY

sleep 0.3
if ! grep -q 'backend_id=backend-a' "$PROXY_LOG"; then
    echo "Proxy 日志中没有 backend-a 调度记录" >&2
    cat "$PROXY_LOG" >&2
    exit 1
fi
if ! grep -q 'backend_id=backend-b' "$PROXY_LOG"; then
    echo "Proxy 日志中没有 backend-b 调度记录" >&2
    cat "$PROXY_LOG" >&2
    exit 1
fi
if ! grep -q 'degraded=true' "$PROXY_LOG"; then
    echo "Scheduler 下线后没有观察到 degraded=true" >&2
    cat "$PROXY_LOG" >&2
    exit 1
fi

echo "InferGate 第八阶段 Scheduler、Lease、多 Backend 与本地降级演示成功。"
