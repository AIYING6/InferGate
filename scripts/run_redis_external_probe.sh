#!/usr/bin/env bash
set -euo pipefail
PROBE=${1:?usage: $0 <infer-redis-reality-probe> [host] [port] [password|-] [db]}
HOST=${2:-127.0.0.1}
PORT=${3:-6379}
PASSWORD=${4:--}
DB=${5:-0}
exec "$PROBE" "$HOST" "$PORT" "$PASSWORD" "$DB"
