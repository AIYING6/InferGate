#!/usr/bin/env bash
# Runs the trace-driven scheduler benchmark. The simulator keeps its own
# per-backend KV cache as ground truth; the aware policy only sees what
# SchedulerCore learned from completions. See docs/BENCHMARK_RESULTS.md.
set -euo pipefail

BUILD_DIR=${1:-build-release}
REQUESTS=${REQUESTS:-10000}
RATE=${RATE:-40}
WORKLOAD=${WORKLOAD:-multiturn}
JSONL=${JSONL:-}
BINARY="$BUILD_DIR/bin/infer-scheduler-benchmark"

if [[ ! -x "$BINARY" ]]; then
  echo "missing benchmark binary: $BINARY" >&2
  echo "build it with: cmake --build $BUILD_DIR --target infer-scheduler-benchmark" >&2
  exit 2
fi

ARGS=(--workload "$WORKLOAD" --requests "$REQUESTS" --rate "$RATE")
if [[ -n "$JSONL" ]]; then
  ARGS+=(--jsonl "$JSONL")
fi

"$BINARY" "${ARGS[@]}"
