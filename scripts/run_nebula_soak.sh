#!/usr/bin/env bash
# NebulaRPC long-running soak with deterministic transport-failure injection.
#
# Runs nebula_soak for SOAK_SECONDS (default 1800 = 30 min; use 3600 for 60
# min). The binary keeps one shared RpcConnectionPool busy from several caller
# threads with idempotent retries enabled and force-closes a connection every
# SOAK_KICK_EVERY server calls, so every logical call must be recovered by the
# retry path. It samples RSS / open FDs / pool and server counters every
# SOAK_SAMPLE_INTERVAL_SECONDS (baseline after SOAK_WARMUP_SECONDS) and exits
# non-zero when any call fails, no fault was injected, server-side active calls
# remain, or RSS/FD growth exceeds the limits.
#
# Usage:
#   run_nebula_soak.sh [BUILD_DIR] [OUT_DIR]
#
# Env:
#   SOAK_SECONDS                    duration in seconds (default 1800)
#   SOAK_SAMPLE_INTERVAL_SECONDS    resource/counter sample period (default 30)
#   SOAK_WARMUP_SECONDS             baseline sample time (default 30)
#   SOAK_CLIENT_THREADS             caller threads (default 4)
#   SOAK_KICK_EVERY                 force-close every Nth server call (default 200)
#   SOAK_MAX_RSS_GROWTH_MB          allowed RSS growth over baseline (default 16)
#   SOAK_MAX_FD_GROWTH              allowed open-FD growth over baseline (default 8)
#   SOAK_QUIET=1                    write the raw log to OUT/soak.log only and
#                                   print nothing except the final result line
#
# Outputs in OUT_DIR:
#   soak.log       full stdout/stderr (config line + sample lines + done line)
#   summary.json   the NEBULA_SOAK_DONE payload
#   samples.jsonl  one NEBULA_SOAK_SAMPLE payload per line
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
BUILD=${1:-$ROOT/build/release}
OUT=${2:-$ROOT/benchmark-output/nebula-soak}
DURATION=${SOAK_SECONDS:-1800}
SAMPLE_INTERVAL=${SOAK_SAMPLE_INTERVAL_SECONDS:-30}
WARMUP=${SOAK_WARMUP_SECONDS:-30}
CLIENT_THREADS=${SOAK_CLIENT_THREADS:-4}
KICK_EVERY=${SOAK_KICK_EVERY:-200}
MAX_RSS_MB=${SOAK_MAX_RSS_GROWTH_MB:-16}
MAX_FD_GROWTH=${SOAK_MAX_FD_GROWTH:-8}

BIN="$BUILD/bin/nebula_soak"
if [[ ! -x "$BIN" ]]; then
    echo "missing $BIN (configure with -DNEBULA_BUILD_BENCHMARKS=ON)" >&2
    exit 2
fi
if ! command -v python3 >/dev/null 2>&1; then
    echo "python3 is required to validate the soak summary" >&2
    exit 2
fi

mkdir -p "$OUT"

ARGS=(
    --duration-seconds "$DURATION"
    --sample-interval-seconds "$SAMPLE_INTERVAL"
    --warmup-seconds "$WARMUP"
    --client-threads "$CLIENT_THREADS"
    --kick-every "$KICK_EVERY"
    --max-rss-growth-mb "$MAX_RSS_MB"
    --max-fd-growth "$MAX_FD_GROWTH"
)

set +e
if [[ "${SOAK_QUIET:-0}" == "1" ]]; then
    # Caller captures only the final NEBULA_SOAK_OK line; the raw run log
    # (including expected per-kick transport warnings) stays in OUT/soak.log.
    "$BIN" "${ARGS[@]}" >"$OUT/soak.log" 2>&1
    STATUS=$?
else
    "$BIN" "${ARGS[@]}" 2>&1 | tee "$OUT/soak.log"
    STATUS=${PIPESTATUS[0]}
fi
set -e

grep '^NEBULA_SOAK_DONE ' "$OUT/soak.log" | sed 's/^NEBULA_SOAK_DONE //' > "$OUT/summary.json" || true
grep '^NEBULA_SOAK_SAMPLE ' "$OUT/soak.log" | sed 's/^NEBULA_SOAK_SAMPLE //' > "$OUT/samples.jsonl" || true

if [[ ! -s "$OUT/summary.json" ]]; then
    echo "NEBULA_SOAK_FAILED no NEBULA_SOAK_DONE line (exit=$STATUS) out=$OUT" >&2
    exit 1
fi

python3 - "$OUT/summary.json" "$OUT" <<'PY'
import json
import sys

summary_path, out_dir = sys.argv[1], sys.argv[2]
with open(summary_path, encoding='utf-8') as handle:
    summary = json.load(handle)
if summary.get('pass') is not True:
    print(f"NEBULA_SOAK_FAILED pass=false failure={summary.get('failure')!r} out={out_dir}",
          file=sys.stderr)
    sys.exit(1)
print(
    "NEBULA_SOAK_OK ok={ok} failed={failed} kicks={kicks} rps={rps:.1f} "
    "elapsed_s={elapsed:.1f} rss_growth_kb={rss} fd_growth={fds} out={out}".format(
        ok=summary['ok'],
        failed=summary['failed'],
        kicks=summary['kicks'],
        rps=summary['throughput_rps'],
        elapsed=summary['elapsed_s'],
        rss=summary['rss_growth_kb'],
        fds=summary['fd_growth'],
        out=out_dir,
    )
)
PY

if [[ "$STATUS" -ne 0 ]]; then
    echo "NEBULA_SOAK_FAILED binary exit=$STATUS out=$OUT" >&2
    exit "$STATUS"
fi
