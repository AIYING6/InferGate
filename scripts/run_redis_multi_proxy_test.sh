#!/usr/bin/env bash
set -euo pipefail
BACKEND=${1:?usage: $0 <infer-mock-backend> <infergate-proxy> [redis-host] [redis-port]}
PROXY=${2:?usage: $0 <infer-mock-backend> <infergate-proxy> [redis-host] [redis-port]}
REDIS_HOST=${3:-127.0.0.1}
REDIS_PORT=${4:-6379}
BACKEND_PORT=${BACKEND_PORT:-19321}
PROXY1_PORT=${PROXY1_PORT:-18321}
PROXY2_PORT=${PROXY2_PORT:-18322}
SECRET='redis-integration-secret-0123456789'
TMP=$(mktemp -d)
PIDS=()
cleanup(){
  for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
  for p in "${PIDS[@]}"; do wait "$p" 2>/dev/null || true; done
  rm -rf "$TMP"
}
trap cleanup EXIT
TOKEN=$(SECRET="$SECRET" python3 - <<'PY'
import base64,hashlib,hmac,json,time
import os
secret=os.environ['SECRET'].encode()
def b64(x): return base64.urlsafe_b64encode(x).rstrip(b'=').decode()
now=int(time.time()); h=b64(json.dumps({'alg':'HS256','typ':'JWT'},separators=(',',':')).encode()); p=b64(json.dumps({'sub':'integration-user','iat':now-1,'exp':now+300},separators=(',',':')).encode()); s=b64(hmac.new(secret,f'{h}.{p}'.encode(),hashlib.sha256).digest()); print(f'{h}.{p}.{s}')
PY
)
BODY='{"model":"demo-model","messages":[{"role":"user","content":"redis-multi-proxy"}],"stream":false}'
"$BACKEND" "$BACKEND_PORT" >"$TMP/backend.log" 2>&1 & PIDS+=("$!")
"$PROXY" "$PROXY1_PORT" 127.0.0.1 "$BACKEND_PORT" 262144 1048576 direct "$SECRET" redis "$REDIS_HOST" "$REDIS_PORT" 100 >"$TMP/proxy1.log" 2>&1 & PIDS+=("$!")
"$PROXY" "$PROXY2_PORT" 127.0.0.1 "$BACKEND_PORT" 262144 1048576 direct "$SECRET" redis "$REDIS_HOST" "$REDIS_PORT" 100 >"$TMP/proxy2.log" 2>&1 & PIDS+=("$!")
for port in "$PROXY1_PORT" "$PROXY2_PORT"; do for _ in $(seq 1 100); do curl -fsS "http://127.0.0.1:${port}/healthz" >/dev/null 2>&1 && break; sleep 0.03; done; done
code=$(curl -sS -o "$TMP/first.json" -w '%{http_code}' -H 'Content-Type: application/json' -H "Authorization: Bearer $TOKEN" -H 'Idempotency-Key: shared-A' -d "$BODY" "http://127.0.0.1:${PROXY1_PORT}/v1/chat/completions")
[[ "$code" == 200 ]]
kill "${PIDS[0]}" 2>/dev/null || true
code=$(curl -sS -o "$TMP/replay.json" -w '%{http_code}' -H 'Content-Type: application/json' -H "Authorization: Bearer $TOKEN" -H 'Idempotency-Key: shared-A' -d "$BODY" "http://127.0.0.1:${PROXY2_PORT}/v1/chat/completions")
[[ "$code" == 200 ]]
cmp "$TMP/first.json" "$TMP/replay.json"
echo 'MULTI_PROXY_REDIS_IDEMPOTENCY_OK first_proxy=200 second_proxy_replay=200 backend_stopped=true'
