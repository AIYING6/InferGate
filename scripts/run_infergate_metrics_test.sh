#!/usr/bin/env bash
set -euo pipefail

BACKEND_BIN=${1:?missing infer-mock-backend path}
PROXY_BIN=${2:?missing infergate-proxy path}
BACKEND_PORT=${3:-19601}
PROXY_PORT=${4:-18601}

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

"$BACKEND_BIN" "$BACKEND_PORT" 5 200 >"$BACKEND_LOG" 2>&1 &
BACKEND_PID=$!
"$PROXY_BIN" "$PROXY_PORT" 127.0.0.1 "$BACKEND_PORT" >"$PROXY_LOG" 2>&1 &
PROXY_PID=$!

python3 - "$PROXY_PORT" <<'PY'
import http.client
import sys
import time

port = int(sys.argv[1])


def request(path):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
    conn.request("GET", path)
    response = conn.getresponse()
    payload = response.read().decode("utf-8")
    headers = {key.lower(): value for key, value in response.getheaders()}
    status = response.status
    conn.close()
    return status, headers, payload


def wait_ready():
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        try:
            status, _, _ = request("/healthz")
            if status == 200:
                return
        except OSError:
            pass
        time.sleep(0.05)
    raise AssertionError("proxy did not become ready")


def samples(payload):
    result = {}
    for line in payload.splitlines():
        if not line or line.startswith("#") or "{" in line:
            continue
        name, value = line.split(None, 1)
        result[name] = float(value)
    return result

wait_ready()
status, headers, before_payload = request("/metrics")
assert status == 200
assert headers.get("content-type", "").startswith("text/plain; version=0.0.4")
assert "# TYPE infergate_ttft_milliseconds histogram" in before_payload
for boundary in ("25", "50", "100", "250", "500", "1000", "+Inf"):
    assert f'infergate_ttft_milliseconds_bucket{{le="{boundary}"}} ' in before_payload
assert "infergate_ttft_milliseconds_sum " in before_payload
assert "infergate_ttft_milliseconds_count " in before_payload
assert "# TYPE infergate_prefix_affinity histogram" in before_payload
for boundary in ("0.25", "0.5", "0.75", "1", "+Inf"):
    assert f'infergate_prefix_affinity_bucket{{le="{boundary}"}} ' in before_payload
assert "infergate_prefix_affinity_sum " in before_payload
assert "infergate_prefix_affinity_count " in before_payload
assert "# TYPE infergate_prefix_cache_hits_total counter" in before_payload
assert "infergate_prefix_cache_hits_total " in before_payload
assert "# TYPE infergate_prefix_cache_full_hits_total counter" in before_payload
assert "infergate_prefix_cache_full_hits_total " in before_payload

before = samples(before_payload)
status, _, _ = request("/missing")
assert status == 404
status, _, after_payload = request("/metrics")
assert status == 200
after = samples(after_payload)
assert after["infergate_requests_total"] > before["infergate_requests_total"]
assert after["infergate_requests_rejected_total"] > before["infergate_requests_rejected_total"]
# This proxy runs without a scheduler, so no request ever reaches a
# scheduling decision and the affinity series must stay empty rather than
# report 0 for every request. A rejected 404 has no backend either.
# hits <= count is the histogram/counter consistency invariant.
for name in ("infergate_prefix_affinity_count", "infergate_prefix_affinity_sum",
             "infergate_prefix_cache_hits_total", "infergate_prefix_cache_full_hits_total"):
    assert after[name] == 0, (name, after[name])
print("INFERGATE_METRICS_TEST_PASS")
PY
