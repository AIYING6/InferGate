#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
EXT=${EXTERNAL_EXPERIMENT_ROOT:-$ROOT/.external}
ENV_FILE=${EXTERNAL_ENV_FILE:-$EXT/external-experiments.env}
[[ -f "$ENV_FILE" ]] || { echo "missing $ENV_FILE; run scripts/setup_external_experiments.sh" >&2; exit 2; }
# shellcheck disable=SC1090
source "$ENV_FILE"
BUILD=${EXTERNAL_BUILD_DIR:-$ROOT/build/release}
STAMP=$(date +%Y%m%d-%H%M%S)
BASE="$ROOT/benchmark-output/external-$STAMP"
mkdir -p "$BASE"
python3 "$ROOT/scripts/capture_environment.py" "$BASE/environment.json" --command "$0"

echo "=== 1/2 Real llama.cpp direct vs InferGate ==="
REAL_BENCH_DIR="$BASE/real-serving" "$ROOT/scripts/run_real_llama_end_to_end.sh"

echo "=== 2/2 Reliability soak ==="
SOAK_SECONDS=${SOAK_SECONDS:-60} "$ROOT/scripts/run_soak.sh" "$BUILD" "$BASE/soak"

python3 "$ROOT/scripts/render_external_results.py" "$BASE"
echo "EXTERNAL_EXPERIMENT_SUITE_OK out=$BASE report=$BASE/EVIDENCE_REPORT.md"
