#!/usr/bin/env bash
set -euo pipefail
BACKEND="$1"; PROXY="$2"; BACKEND_PORT="${3:-19201}"; PROXY_PORT="${4:-18201}"
SECRET='infergate-integration-secret-0123456789'
TMP="$(mktemp -d)"
BACKEND_PID=''; PROXY_PID=''
cleanup(){ [[ -n "$PROXY_PID" ]] && kill "$PROXY_PID" 2>/dev/null || true; [[ -n "$BACKEND_PID" ]] && kill "$BACKEND_PID" 2>/dev/null || true; rm -rf "$TMP"; }
trap cleanup EXIT
TOKEN=$(python3 - <<'PY'
import base64,hashlib,hmac,json,time
secret=b'infergate-integration-secret-0123456789'
def b64(x): return base64.urlsafe_b64encode(x).rstrip(b'=').decode()
now=int(time.time())
h=b64(json.dumps({'alg':'HS256','typ':'JWT'},separators=(',',':')).encode())
p=b64(json.dumps({'sub':'integration-user','tenant':'t1','api_key_id':'k1','iat':now-1,'exp':now+300},separators=(',',':')).encode())
s=b64(hmac.new(secret,f'{h}.{p}'.encode(),hashlib.sha256).digest())
print(f'{h}.{p}.{s}')
PY
)
BODY='{"model":"demo-model","messages":[{"role":"user","content":"hello"}],"stream":false}'
"$BACKEND" "$BACKEND_PORT" >"$TMP/backend.log" 2>&1 & BACKEND_PID=$!
INFERGATE_ACCESS_LOG=console "$PROXY" "$PROXY_PORT" 127.0.0.1 "$BACKEND_PORT" 262144 1048576 direct "$SECRET" >"$TMP/proxy.log" 2>&1 & PROXY_PID=$!
for _ in $(seq 1 50); do if curl -sS "http://127.0.0.1:${PROXY_PORT}/healthz" >/dev/null 2>&1; then break; fi; sleep 0.05; done
code=$(curl -sS -o "$TMP/unauth.json" -w '%{http_code}' -H 'Content-Type: application/json' -d "$BODY" "http://127.0.0.1:${PROXY_PORT}/v1/chat/completions")
[[ "$code" == 401 ]]
code=$(curl -sS -o "$TMP/first.json" -w '%{http_code}' -H 'Content-Type: application/json' -H "Authorization: Bearer $TOKEN" -H 'Idempotency-Key: req-A' -d "$BODY" "http://127.0.0.1:${PROXY_PORT}/v1/chat/completions")
[[ "$code" == 200 ]]
kill "$BACKEND_PID" 2>/dev/null || true; wait "$BACKEND_PID" 2>/dev/null || true; BACKEND_PID=''
code=$(curl -sS -o "$TMP/replay.json" -w '%{http_code}' -H 'Content-Type: application/json' -H "Authorization: Bearer $TOKEN" -H 'Idempotency-Key: req-A' -d "$BODY" "http://127.0.0.1:${PROXY_PORT}/v1/chat/completions")
[[ "$code" == 200 ]]
cmp "$TMP/first.json" "$TMP/replay.json"
OTHER='{"model":"demo-model","messages":[{"role":"user","content":"different"}],"stream":false}'
code=$(curl -sS -o "$TMP/conflict.json" -w '%{http_code}' -H 'Content-Type: application/json' -H "Authorization: Bearer $TOKEN" -H 'Idempotency-Key: req-A' -d "$OTHER" "http://127.0.0.1:${PROXY_PORT}/v1/chat/completions")
[[ "$code" == 409 ]]
grep -q 'idempotency_replay=true' "$TMP/proxy.log"
echo 'AUTH_IDEMPOTENCY_INTEGRATION_OK unauth=401 first=200 replay=200 conflict=409 backend_stopped_before_replay=true'
