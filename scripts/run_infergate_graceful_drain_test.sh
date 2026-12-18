#!/usr/bin/env bash
# Graceful drain integration test (sgl-router --shutdown-drain-secs semantics).
#
# Verifies that after SIGTERM the proxy:
#   1. flips GET /readyz to 503 while GET /healthz stays 200 (liveness untouched)
#   2. rejects *new* chat requests with 503 code=draining
#   3. lets an *in-flight* SSE request finish with 200 + [DONE]
#   4. exits on its own once the in-flight request drains (no second signal)
set -euo pipefail

BACKEND_BIN=${1:?missing infer-mock-backend path}
PROXY_BIN=${2:?missing infergate-proxy path}
BACKEND_PORT=${3:-19701}
PROXY_PORT=${4:-18701}

WORK_DIR=$(mktemp -d)
BACKEND_LOG="$WORK_DIR/backend.log"
PROXY_LOG="$WORK_DIR/proxy.log"
BACKEND_PID=''; PROXY_PID=''

cleanup() {
    for pid in "$PROXY_PID" "$BACKEND_PID"; do
        [[ -n "$pid" ]] && kill "$pid" 2>/dev/null || true
    done
    for pid in "$PROXY_PID" "$BACKEND_PID"; do
        [[ -n "$pid" ]] && wait "$pid" 2>/dev/null || true
    done
    rm -rf "$WORK_DIR"
}
trap cleanup EXIT

# argv: port delay_ms forced_status first_token_ms token_interval_ms event_count
# 40 events x 60ms -> ~2.4s stream, long enough to still be in flight at SIGTERM
# yet well inside the 5s drain window.
"$BACKEND_BIN" "$BACKEND_PORT" 5 200 40 60 40 >"$BACKEND_LOG" 2>&1 &
BACKEND_PID=$!

# Drain window of 5s is generous for CI; the test itself should finish in ~2s.
INFERGATE_DRAIN_SECS=5 INFERGATE_ACCESS_LOG=console \
    "$PROXY_BIN" "$PROXY_PORT" 127.0.0.1 "$BACKEND_PORT" >"$PROXY_LOG" 2>&1 &
PROXY_PID=$!

python3 - "$PROXY_PORT" "$PROXY_PID" <<'PY'
import http.client
import json
import os
import signal
import subprocess
import sys
import threading
import time

port = int(sys.argv[1])
proxy_pid = int(sys.argv[2])

BODY = json.dumps({
    "model": "demo-model",
    "messages": [{"role": "user", "content": "drain-me"}],
    "stream": True,
})


def get(path):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
    conn.request("GET", path)
    response = conn.getresponse()
    payload = response.read().decode("utf-8")
    status = response.status
    conn.close()
    return status, payload


def post_chat(timeout=10):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    conn.request("POST", "/v1/chat/completions", body=BODY,
                 headers={"Content-Type": "application/json"})
    response = conn.getresponse()
    status = response.status
    chunks = []
    while True:
        piece = response.read(256)
        if not piece:
            break
        chunks.append(piece.decode("utf-8", "replace"))
    conn.close()
    return status, "".join(chunks)


# 1. Wait until the proxy is accepting traffic.
deadline = time.monotonic() + 5
while time.monotonic() < deadline:
    try:
        if get("/healthz")[0] == 200:
            break
    except OSError:
        pass
    time.sleep(0.05)
else:
    raise AssertionError("proxy did not become healthy")

# Before drain: readyz must be 200 with status=ready.
status, payload = get("/readyz")
assert status == 200, (status, payload)
assert json.loads(payload)["status"] == "ready", payload

# 2. Start a long SSE request in the background; it must survive the drain.
inflight = {}


def run_inflight():
    try:
        inflight["result"] = post_chat()
    except Exception as error:  # noqa: BLE001
        inflight["error"] = repr(error)


worker = threading.Thread(target=run_inflight)
worker.start()
time.sleep(0.25)  # let the request reach the backend and begin streaming

# 3. Send SIGTERM. The proxy must enter drain mode, not die.
os.kill(proxy_pid, signal.SIGTERM)

# readyz flips to 503 within the 100ms tick; healthz stays 200.
deadline = time.monotonic() + 3
while time.monotonic() < deadline:
    try:
        if get("/readyz")[0] == 503:
            break
    except OSError:
        pass
    time.sleep(0.05)
else:
    raise AssertionError("/readyz did not flip to 503 after SIGTERM")

status, payload = get("/healthz")
assert status == 200, (status, payload)
status, payload = get("/readyz")
assert status == 503, (status, payload)
assert json.loads(payload)["status"] == "draining", payload

# 4. A *new* chat request is refused with 503 code=draining, while the
#    in-flight one keeps going.
status, payload = post_chat(timeout=3)
assert status == 503, (status, payload)
assert json.loads(payload)["error"]["code"] == "draining", payload

# 5. The in-flight SSE request must still complete normally.
worker.join(timeout=8)
assert "error" not in inflight, inflight.get("error")
status, body = inflight["result"]
assert status == 200, (status, body[:300])
assert "[DONE]" in body, body[-300:]

# 6. The proxy must exit on its own once drained (no second signal needed).
#    `wait` is done by the shell (cleanup trap), so here we just observe the
#    process disappearing within the drain window + slack.
deadline = time.monotonic() + 8
while time.monotonic() < deadline:
    try:
        os.kill(proxy_pid, 0)
    except ProcessLookupError:
        break
    time.sleep(0.1)
else:
    raise AssertionError("proxy did not exit after drain completed")

print("INFERGATE_GRACEFUL_DRAIN_TEST_PASS")
PY

# The python block already asserted the proxy exited; make sure the shell
# wrapper sees a clean exit so the trap's `wait` does not report 143 as failure.
if kill -0 "$PROXY_PID" 2>/dev/null; then
    echo 'proxy still alive after drain window' >&2
    exit 1
fi
PROXY_PID=''
echo "GRACEFUL_DRAIN_OK"
