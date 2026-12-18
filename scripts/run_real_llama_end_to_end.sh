#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
EXT=${EXTERNAL_EXPERIMENT_ROOT:-$ROOT/.external}
ENV_FILE=${EXTERNAL_ENV_FILE:-$EXT/external-experiments.env}
[[ -f "$ENV_FILE" ]] || { echo "missing $ENV_FILE; run setup_external_experiments.sh" >&2; exit 2; }
# shellcheck disable=SC1090
source "$ENV_FILE"
BUILD=${EXTERNAL_BUILD_DIR:-$ROOT/build/release}
PROXY="$BUILD/bin/infergate-proxy"
[[ -x "$PROXY" ]] || { echo "missing $PROXY" >&2; exit 2; }
DIRECT_PORT=${LLAMA_DIRECT_PORT:-8081}
PROXY_PORT=${INFERGATE_REAL_PORT:-18080}
OUT=${REAL_BENCH_DIR:-$ROOT/benchmark-output/real-serving}
REQ=${REAL_BENCH_REQUESTS:-40}
CONC=${REAL_BENCH_CONCURRENCY:-4}
BACKEND_CONNECTIONS=${INFERGATE_REAL_BACKEND_CONNECTIONS:-4}
mkdir -p "$OUT"

cleanup(){
  kill "${PROXY_PID:-}" 2>/dev/null || true
  wait "${PROXY_PID:-}" 2>/dev/null || true
  if [[ "${KEEP_LLAMA_SERVER:-0}" != "1" && -n "${LLAMA_PID:-}" ]]; then
    kill "$LLAMA_PID" 2>/dev/null || true
    wait "$LLAMA_PID" 2>/dev/null || true
    rm -f "$OUT/llama-server.pid"
  fi
}
trap cleanup EXIT
LLAMA_RUN_DIR="$OUT" "$ROOT/scripts/start_llama_cpp_backend.sh"
LLAMA_PID=$(cat "$OUT/llama-server.pid")

INFERGATE_FRONTEND_IO_THREADS=${INFERGATE_FRONTEND_IO_THREADS:-4} \
INFERGATE_BACKEND_IO_THREADS=${INFERGATE_BACKEND_IO_THREADS:-2} \
"$PROXY" "$PROXY_PORT" 127.0.0.1 "$DIRECT_PORT" 262144 1048576 direct - local \
  127.0.0.1 6379 1000 30000 "$BACKEND_CONNECTIONS" >"$OUT/infergate-real.log" 2>&1 &
PROXY_PID=$!
for _ in $(seq 1 100); do
  if curl -fsS "http://127.0.0.1:$PROXY_PORT/healthz" >/dev/null 2>&1; then break; fi
  sleep 0.1
done
curl -fsS "http://127.0.0.1:$PROXY_PORT/healthz" >/dev/null

CMD="REAL_BENCH_MODEL=$LLAMA_MODEL_ALIAS REAL_BENCH_ENDPOINTS=direct=http://127.0.0.1:$DIRECT_PORT;infergate=http://127.0.0.1:$PROXY_PORT REAL_BENCH_REQUESTS=$REQ REAL_BENCH_CONCURRENCY=$CONC"
python3 "$ROOT/scripts/capture_environment.py" "$OUT/environment.json" --command "$CMD"
REAL_BENCH_MODEL="$LLAMA_MODEL_ALIAS" \
REAL_BENCH_ENDPOINTS="direct=http://127.0.0.1:$DIRECT_PORT;infergate=http://127.0.0.1:$PROXY_PORT" \
REAL_BENCH_REQUESTS="$REQ" REAL_BENCH_CONCURRENCY="$CONC" \
REAL_BENCH_OUT="$OUT/summary.json" \
"$ROOT/scripts/run_infergate_real_backend_benchmark.sh"
echo "REAL_LLAMA_END_TO_END_OK out=$OUT"
