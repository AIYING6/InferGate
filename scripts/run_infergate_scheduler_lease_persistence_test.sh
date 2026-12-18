#!/usr/bin/env bash
# End-to-end test: scheduler lease persistence across a crash.
#
# What this proves (and a unit test with a FakeRedis cannot):
#   1. A real scheduler writes a lease to a real Redis the moment PickEndpoint
#      is served through the real RPC path.
#   2. kill -9 (no drain, no cleanup) loses nothing: the successor process
#      restores the lease and rebuilds active_leases from it, so the backend
#      is not treated as idle while it is still streaming.
#   3. The restored lease expires on schedule and the Redis-backed reaper
#      removes both the zset member and the lease key.
#
# Topology: private redis-server (random port, no persistence) + mock backend
# (slow stream) + infer-scheduler (redis lease store) + infergate-proxy
# (scheduler mode). All processes are started and cleaned up by this script.
#
# usage: run_infergate_scheduler_lease_persistence_test.sh <infer-mock-backend> <infer-scheduler> <infergate-proxy> [base-port]
set -euo pipefail

BACKEND_BIN=${1:?missing infer-mock-backend path}
SCHEDULER_BIN=${2:?missing infer-scheduler path}
PROXY_BIN=${3:?missing infergate-proxy path}
BASE_PORT=${4:-19700}

BACKEND_PORT=$((BASE_PORT + 1))
SCHEDULER_PORT=$((BASE_PORT + 2))
PROXY_PORT=$((BASE_PORT + 3))
REDIS_PORT=$((BASE_PORT + 4))
KEY_PREFIX="ig-lease-e2e-$$"

WORK_DIR=$(mktemp -d)
BACKEND_PID=''; SCHEDULER_PID=''; PROXY_PID=''; REDIS_PID=''
cleanup() {
    for pid in "$PROXY_PID" "$SCHEDULER_PID" "$BACKEND_PID" "$REDIS_PID"; do
        [[ -n "$pid" ]] && kill -9 "$pid" 2>/dev/null || true
    done
    for pid in "$PROXY_PID" "$SCHEDULER_PID" "$BACKEND_PID" "$REDIS_PID"; do
        [[ -n "$pid" ]] && wait "$pid" 2>/dev/null || true
    done
    rm -rf "$WORK_DIR"
}
trap cleanup EXIT

fail() { echo "LEASE_PERSISTENCE_FAIL: $*" >&2; exit 1; }

# --- private Redis: random high port, no disk persistence, no external deps ---
if ! command -v redis-server >/dev/null 2>&1; then
    echo "[skip] redis-server not found; lease persistence e2e test skipped"
    exit 0
fi
redis-server --port "$REDIS_PORT" --bind 127.0.0.1 --save "" --appendonly no \
    --dir "$WORK_DIR" --logfile "$WORK_DIR/redis.log" --daemonize no \
    >"$WORK_DIR/redis.stdout" 2>&1 &
REDIS_PID=$!
redis_cli() { redis-cli -p "$REDIS_PORT" "$@"; }
for _ in $(seq 1 100); do
    if redis_cli PING >/dev/null 2>&1; then break; fi
    kill -0 "$REDIS_PID" 2>/dev/null || { cat "$WORK_DIR/redis.log" >&2; fail "redis-server exited early"; }
    sleep 0.05
done
redis_cli PING >/dev/null 2>&1 || fail "redis-server did not answer PING"

# --- scheduler config: short TTL so the expiry half of the test runs fast ---
# lease_ttl_ms=3000: the proxy renews every ~1s (ttl/3), so a healthy lease
# stays alive indefinitely; after the scheduler is killed the lease can no
# longer be renewed and expires ~3s later, which is exactly the window the
# successor must restore within.
cat >"$WORK_DIR/backends.json" <<JSON
{
  "lease_ttl_ms": 3000,
  "redis": { "host": "127.0.0.1", "port": $REDIS_PORT, "key_prefix": "$KEY_PREFIX" },
  "backends": [{
    "backend_id": "streaming-backend",
    "host": "127.0.0.1",
    "port": $BACKEND_PORT,
    "models": ["demo-model"],
    "capacity": 4,
    "ewma_ttft_ms": 10,
    "max_context_tokens": 8192,
    "max_output_tokens": 2048,
    "supports_streaming": true,
    "lifecycle": "Ready",
    "health": "Healthy",
    "circuit": "Closed"
  }]
}
JSON

start_scheduler() {
    : >"$WORK_DIR/scheduler.log"
    "$SCHEDULER_BIN" "$SCHEDULER_PORT" "$WORK_DIR/backends.json" >"$WORK_DIR/scheduler.log" 2>&1 &
    SCHEDULER_PID=$!
    for _ in $(seq 1 100); do
        if grep -q "InferScheduler listening" "$WORK_DIR/scheduler.log" 2>/dev/null; then return; fi
        kill -0 "$SCHEDULER_PID" 2>/dev/null || { cat "$WORK_DIR/scheduler.log" >&2; fail "scheduler exited early"; }
        sleep 0.05
    done
    fail "scheduler did not start"
}

# --- proxy config: exercise the --config path instead of 14 positionals ---
cat >"$WORK_DIR/proxy.json" <<JSON
{
  "listen_port": $PROXY_PORT,
  "backend": { "host": "127.0.0.1", "port": $SCHEDULER_PORT },
  "mode": "scheduler",
  "backend_request_timeout_ms": 60000,
  "console_access_log": true
}
JSON

# Mock backend: 100 events x 100ms = ~10s stream, long enough to stay in flight
# across the scheduler kill/restart cycle.
"$BACKEND_BIN" "$BACKEND_PORT" 0 200 200 100 100 0 0 streaming-backend >"$WORK_DIR/backend.log" 2>&1 &
BACKEND_PID=$!

start_scheduler
grep -q "lease_store=redis" "$WORK_DIR/scheduler.log" || fail "scheduler did not pick up the redis lease store config"
grep -o "restored_leases=[0-9]*" "$WORK_DIR/scheduler.log" | grep -q "restored_leases=0" \
    || fail "fresh scheduler should restore 0 leases"

"$PROXY_BIN" --config "$WORK_DIR/proxy.json" >"$WORK_DIR/proxy.log" 2>&1 &
PROXY_PID=$!
for _ in $(seq 1 100); do
    if curl -fsS "http://127.0.0.1:${PROXY_PORT}/healthz" >/dev/null 2>&1; then break; fi
    sleep 0.05
done
curl -fsS "http://127.0.0.1:${PROXY_PORT}/healthz" >/dev/null 2>&1 || fail "proxy did not become healthy"

# ---------------------------------------------------------------------------
# 1. A streaming request goes through the real RPC path and lands in Redis.
# ---------------------------------------------------------------------------
BODY='{"model":"demo-model","messages":[{"role":"user","content":"lease-persist"}],"stream":true}'
curl -sS -N --max-time 60 -o "$WORK_DIR/stream.out" \
    -H 'Content-Type: application/json' -d "$BODY" \
    "http://127.0.0.1:${PROXY_PORT}/v1/chat/completions" &
CURL_PID=$!

lease_count() { redis_cli ZCARD "${KEY_PREFIX}:leases"; }
for _ in $(seq 1 100); do
    [[ "$(lease_count)" == 1 ]] && break
    sleep 0.05
done
[[ "$(lease_count)" == 1 ]] || fail "expected exactly 1 lease in redis during an in-flight stream, got $(lease_count)"
# Lease payload must carry the backend attribution the restore relies on.
FIRST_LEASE_ID=$(redis_cli ZRANGE "${KEY_PREFIX}:leases" 0 0 | head -1)
PAYLOAD=$(redis_cli GET "${KEY_PREFIX}:lease:${FIRST_LEASE_ID}")
[[ "$PAYLOAD" == streaming-backend\|* ]] || fail "lease payload does not start with backend id: '$PAYLOAD'"
# The proxy must have taken a real lease from the scheduler, not a local
# snapshot fallback (which would bypass Redis entirely).
grep -q "degraded to local snapshot" "$WORK_DIR/proxy.log" \
    && fail "proxy fell back to the local snapshot instead of leasing from the scheduler"

# ---------------------------------------------------------------------------
# 2. kill -9: crash, not drain. The stream keeps flowing (proxy talks to the
#    backend directly; only renewals fail). Successor must restore the lease.
# ---------------------------------------------------------------------------
kill -9 "$SCHEDULER_PID"; wait "$SCHEDULER_PID" 2>/dev/null || true; SCHEDULER_PID=''
kill -0 "$CURL_PID" 2>/dev/null || fail "stream finished before the scheduler was killed; make the mock backend slower"
[[ "$(lease_count)" == 1 ]] || fail "lease disappeared from redis after scheduler crash"

: >"$WORK_DIR/scheduler.log"
"$SCHEDULER_BIN" "$SCHEDULER_PORT" "$WORK_DIR/backends.json" >"$WORK_DIR/scheduler.log" 2>&1 &
SCHEDULER_PID=$!
for _ in $(seq 1 100); do
    if grep -q "InferScheduler listening" "$WORK_DIR/scheduler.log" 2>/dev/null; then break; fi
    sleep 0.05
done
# The core assertion: the successor restored the orphaned lease.
grep -o "restored_leases=[0-9]*" "$WORK_DIR/scheduler.log" | grep -q "restored_leases=1" \
    || { cat "$WORK_DIR/scheduler.log" >&2; fail "successor scheduler did not restore the orphaned lease"; }
grep -q "BACKEND_REGISTERED id=streaming-backend .*active_leases=1" "$WORK_DIR/scheduler.log" \
    || fail "successor did not rebuild active_leases=1 on streaming-backend"
# Restore must not duplicate the redis entry.
[[ "$(lease_count)" == 1 ]] || fail "restore mutated the lease table: ZCARD=$(lease_count)"

# ---------------------------------------------------------------------------
# 3. The orphaned lease expires on schedule and the redis-backed reaper
#    removes it. No client will renew it (its proxy-side renewal targets the
#    dead incarnation's lease id), so TTL + one reaper tick is the upper bound.
# ---------------------------------------------------------------------------
wait "$CURL_PID" 2>/dev/null || true
for _ in $(seq 1 80); do
    [[ "$(lease_count)" == 0 ]] && break
    sleep 0.1
done
[[ "$(lease_count)" == 0 ]] || fail "expired lease was not reaped from redis: ZCARD=$(lease_count)"
[[ -z "$(redis_cli GET "${KEY_PREFIX}:lease:${FIRST_LEASE_ID}")" ]] \
    || fail "lease key survived the reap"

echo "LEASE_PERSISTENCE_OK crash=kill-9 restored_leases=1 active_leases_rebuilt=1 expired_reaped=true"
