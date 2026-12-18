#!/usr/bin/env bash
set -euo pipefail
BACKEND_BIN=${1:?backend binary required}
PROBE_BIN=${2:?probe binary required}
PORT=${3:-19301}
TMP=$(mktemp -d)
cleanup() {
  if [[ -n "${PID:-}" ]]; then kill "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true; fi
  rm -rf "$TMP"
}
trap cleanup EXIT
"$BACKEND_BIN" "$PORT" >"$TMP/backend.log" 2>&1 & PID=$!
for _ in $(seq 1 100); do
  if (echo >"/dev/tcp/127.0.0.1/$PORT") 2>/dev/null; then break; fi
  sleep 0.05
done
"$PROBE_BIN" 127.0.0.1 "$PORT" demo-model | tee "$TMP/probe.log"
grep -q '^OPENAI_BACKEND_CONTRACT_OK$' "$TMP/probe.log"
echo 'BACKEND_CONTRACT_INTEGRATION_OK'
