#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
OUT=${REAL_BENCH_OUT:-$ROOT/benchmark-output/real-serving/summary.json}
MODEL=${REAL_BENCH_MODEL:-}
ENDPOINTS=${REAL_BENCH_ENDPOINTS:-}
REQUESTS=${REAL_BENCH_REQUESTS:-100}
CONCURRENCY=${REAL_BENCH_CONCURRENCY:-4}
STRICT=${REAL_BENCH_STRICT:-0}

if [[ -z "$MODEL" || -z "$ENDPOINTS" ]]; then
  echo "REAL_SERVING_BENCHMARK_PENDING reason=REAL_BENCH_MODEL_or_REAL_BENCH_ENDPOINTS_missing"
  echo "Example: REAL_BENCH_MODEL=model.gguf REAL_BENCH_ENDPOINTS='direct=http://127.0.0.1:8081;infergate=http://127.0.0.1:18080' $0"
  [[ "$STRICT" == 1 ]] && exit 3 || exit 0
fi
args=()
IFS=';' read -r -a pairs <<<"$ENDPOINTS"
for pair in "${pairs[@]}"; do args+=(--endpoint "$pair"); done
python3 "$ROOT/scripts/real_openai_replay.py" "${args[@]}" --model "$MODEL" --requests "$REQUESTS" --concurrency "$CONCURRENCY" --api-key "${REAL_BENCH_API_KEY:-}" --output "$OUT"
