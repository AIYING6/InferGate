#!/usr/bin/env bash
set -euo pipefail
PROBE=${1:?path to infer-external-backend-probe}
HOST=${INFERGATE_EXTERNAL_HOST:-127.0.0.1}
PORT=${INFERGATE_EXTERNAL_PORT:-8081}
MODEL=${INFERGATE_EXTERNAL_MODEL:-demo-model}
STREAM_MODE=${INFERGATE_EXTERNAL_STREAM_MODE:-stream}
exec "$PROBE" "$HOST" "$PORT" "$MODEL" "$STREAM_MODE"
