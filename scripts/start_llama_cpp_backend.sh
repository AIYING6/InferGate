#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
EXT=${EXTERNAL_EXPERIMENT_ROOT:-$ROOT/.external}
ENV_FILE=${EXTERNAL_ENV_FILE:-$EXT/external-experiments.env}
[[ -f "$ENV_FILE" ]] || { echo "missing $ENV_FILE; run scripts/setup_external_experiments.sh first" >&2; exit 2; }
# shellcheck disable=SC1090
source "$ENV_FILE"
PORT=${LLAMA_DIRECT_PORT:-8081}
ALIAS=${LLAMA_MODEL_ALIAS:-smollm2-360m}
THREADS=${LLAMA_THREADS:-$(nproc)}
PARALLEL=${LLAMA_PARALLEL:-4}
CTX=${LLAMA_CTX_SIZE:-2048}
OUT=${LLAMA_RUN_DIR:-$ROOT/benchmark-output/real-serving}
mkdir -p "$OUT"
[[ -x "$LLAMA_SERVER_BIN" ]] || { echo "llama-server not executable: $LLAMA_SERVER_BIN" >&2; exit 2; }
[[ -f "$LLAMA_MODEL_PATH" ]] || { echo "model missing: $LLAMA_MODEL_PATH" >&2; exit 2; }
PIDFILE="$OUT/llama-server.pid"
LOG="$OUT/llama-server.log"
if [[ -f "$PIDFILE" ]] && kill -0 "$(cat "$PIDFILE")" 2>/dev/null; then
  echo "llama-server already running pid=$(cat "$PIDFILE")"
  exit 0
fi
"$LLAMA_SERVER_BIN" -m "$LLAMA_MODEL_PATH" --alias "$ALIAS" --host 127.0.0.1 --port "$PORT" \
  --ctx-size "$CTX" --threads "$THREADS" --parallel "$PARALLEL" >"$LOG" 2>&1 &
pid=$!
echo "$pid" > "$PIDFILE"
for _ in $(seq 1 240); do
  if ! kill -0 "$pid" 2>/dev/null; then
    echo "llama-server exited early; see $LOG" >&2
    tail -80 "$LOG" >&2 || true
    exit 1
  fi
  if curl -fsS "http://127.0.0.1:$PORT/v1/models" >/dev/null 2>&1; then
    echo "LLAMA_BACKEND_READY pid=$pid url=http://127.0.0.1:$PORT alias=$ALIAS log=$LOG"
    exit 0
  fi
  sleep 0.5
done
echo "llama-server did not become ready; see $LOG" >&2
exit 1
