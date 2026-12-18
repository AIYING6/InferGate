#!/usr/bin/env bash
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
BUILD=${1:-$ROOT/build/release}
OUT=${2:-$ROOT/benchmark-output/soak}
DURATION=${SOAK_SECONDS:-60}
BACKEND_DELAY_MS=${INFERGATE_SOAK_BACKEND_DELAY_MS:-20}
CONCURRENCY=${INFERGATE_SOAK_CONCURRENCY:-16}
BACKEND_CONNECTIONS=${INFERGATE_SOAK_BACKEND_CONNECTIONS:-16}
PORT_BASE=${SOAK_PORT_BASE:-19400}
MAX_RSS_GROWTH_KB=${INFERGATE_SOAK_MAX_RSS_GROWTH_KB:-32768}
MAX_FD_GROWTH=${INFERGATE_SOAK_MAX_FD_GROWTH:-64}
NEBULA_CLIENT_THREADS=${NEBULA_SOAK_CLIENT_THREADS:-2}
NEBULA_KICK_EVERY=${NEBULA_SOAK_KICK_EVERY:-200}
NEBULA_MAX_RSS_MB=${NEBULA_SOAK_MAX_RSS_GROWTH_MB:-32}
NEBULA_MAX_FD_GROWTH=${NEBULA_SOAK_MAX_FD_GROWTH:-16}
if (( DURATION >= 60 )); then
    NEBULA_WARMUP=${NEBULA_SOAK_WARMUP_SECONDS:-30}
    NEBULA_SAMPLE_INTERVAL=${NEBULA_SOAK_SAMPLE_INTERVAL_SECONDS:-30}
else
    NEBULA_WARMUP=${NEBULA_SOAK_WARMUP_SECONDS:-0}
    NEBULA_SAMPLE_INTERVAL=${NEBULA_SOAK_SAMPLE_INTERVAL_SECONDS:-1}
fi

BACKEND="$BUILD/bin/infer-mock-backend"
PROXY="$BUILD/bin/infergate-proxy"
NEBULA="$BUILD/bin/nebula_soak"
for bin in "$BACKEND" "$PROXY" "$NEBULA"; do
    [[ -x "$bin" ]] || { echo "missing $bin" >&2; exit 2; }
done

mkdir -p "$OUT"
BACKEND_PORT=$((PORT_BASE + 1))
PROXY_PORT=$((PORT_BASE + 2))

cleanup() {
    kill "${PROXY_PID:-}" "${BACKEND_PID:-}" "${NEBULA_PID:-}" 2>/dev/null || true
    wait "${PROXY_PID:-}" 2>/dev/null || true
    wait "${BACKEND_PID:-}" 2>/dev/null || true
    wait "${NEBULA_PID:-}" 2>/dev/null || true
}
trap cleanup EXIT

# NebulaRPC shares the same campaign window: one shared RpcConnectionPool with
# idempotent retries and a connection kill every NEBULA_KICK_EVERY calls. Its
# summary is written to OUT/nebula-soak/summary.json.
SOAK_QUIET=1 \
SOAK_SECONDS="$DURATION" \
SOAK_SAMPLE_INTERVAL_SECONDS="$NEBULA_SAMPLE_INTERVAL" \
SOAK_WARMUP_SECONDS="$NEBULA_WARMUP" \
SOAK_CLIENT_THREADS="$NEBULA_CLIENT_THREADS" \
SOAK_KICK_EVERY="$NEBULA_KICK_EVERY" \
SOAK_MAX_RSS_GROWTH_MB="$NEBULA_MAX_RSS_MB" \
SOAK_MAX_FD_GROWTH="$NEBULA_MAX_FD_GROWTH" \
    bash "$ROOT/scripts/run_nebula_soak.sh" "$BUILD" "$OUT/nebula-soak" \
    >"$OUT/nebula-soak-harness.log" 2>&1 &
NEBULA_PID=$!

# Include ordinary and SSE traffic in the same long-running proxy process.
"$BACKEND" "$BACKEND_PORT" "$BACKEND_DELAY_MS" 200 40 10 4 0 0 \
    >"$OUT/backend.log" 2>&1 &
BACKEND_PID=$!

INFERGATE_FRONTEND_IO_THREADS=${INFERGATE_FRONTEND_IO_THREADS:-4} \
INFERGATE_BACKEND_IO_THREADS=${INFERGATE_BACKEND_IO_THREADS:-2} \
"$PROXY" "$PROXY_PORT" 127.0.0.1 "$BACKEND_PORT" 262144 1048576 direct - local \
    127.0.0.1 6379 1000 30000 "$BACKEND_CONNECTIONS" >"$OUT/infergate.log" 2>&1 &
PROXY_PID=$!

python3 - "$PROXY_PORT" "$PROXY_PID" "$DURATION" "$CONCURRENCY" \
    "$OUT" "$MAX_RSS_GROWTH_KB" "$MAX_FD_GROWTH" <<'PY'
import concurrent.futures
import http.client
import json
import pathlib
import statistics
import sys
import threading
import time

port = int(sys.argv[1])
proxy_pid = int(sys.argv[2])
seconds = int(sys.argv[3])
concurrency = int(sys.argv[4])
out = pathlib.Path(sys.argv[5])
max_rss_growth = int(sys.argv[6])
max_fd_growth = int(sys.argv[7])

nonstream_body = json.dumps({
    'model': 'soak',
    'messages': [{'role': 'user', 'content': 'soak request'}],
    'stream': False,
    'max_tokens': 8,
}).encode()
stream_body = json.dumps({
    'model': 'soak',
    'messages': [{'role': 'user', 'content': 'soak stream'}],
    'stream': True,
    'stream_options': {'include_usage': True},
    'max_tokens': 8,
}).encode()
headers = {'Content-Type': 'application/json'}


def ready():
    deadline = time.time() + 15
    while time.time() < deadline:
        try:
            conn = http.client.HTTPConnection('127.0.0.1', port, timeout=1)
            conn.request('GET', '/healthz')
            response = conn.getresponse()
            response.read()
            status = response.status
            conn.close()
            if status == 200:
                return
        except Exception:
            pass
        time.sleep(0.05)
    raise RuntimeError('proxy not ready')


def resource_sample(pid):
    rss_kb = 0
    fds = -1
    try:
        for line in pathlib.Path(f'/proc/{pid}/status').read_text().splitlines():
            if line.startswith('VmRSS:'):
                rss_kb = int(line.split()[1])
                break
        fds = len(list(pathlib.Path(f'/proc/{pid}/fd').iterdir()))
    except Exception:
        pass
    return {'t': time.time(), 'rss_kb': rss_kb, 'fds': fds}


def resource_summary(samples):
    valid_rss = [sample['rss_kb'] for sample in samples if sample['rss_kb'] > 0]
    valid_fd = [sample['fds'] for sample in samples if sample['fds'] >= 0]
    initial_rss = valid_rss[0] if valid_rss else 0
    final_rss = valid_rss[-1] if valid_rss else 0
    initial_fd = valid_fd[0] if valid_fd else -1
    final_fd = valid_fd[-1] if valid_fd else -1
    return {
        'rss_kb_initial': initial_rss,
        'rss_kb_final': final_rss,
        'rss_kb_max': max(valid_rss) if valid_rss else 0,
        'rss_growth_kb': max(0, final_rss - initial_rss),
        'fds_initial': initial_fd,
        'fds_final': final_fd,
        'fds_max': max(valid_fd) if valid_fd else -1,
        'fd_growth': max(0, final_fd - initial_fd)
        if initial_fd >= 0 and final_fd >= 0 else -1,
    }


def pct(values, fraction):
    if not values:
        return 0.0
    ordered = sorted(values)
    index = min(len(ordered) - 1, int((len(ordered) - 1) * fraction))
    return ordered[index]


ready()
proxy_samples = [resource_sample(proxy_pid)]
stop_samples = threading.Event()


def sample_resources():
    while not stop_samples.wait(1.0):
        proxy_samples.append(resource_sample(proxy_pid))


threading.Thread(target=sample_resources, daemon=True).start()

deadline = time.time() + seconds
lock = threading.Lock()
metrics = {'nonstream_ok': 0, 'stream_ok': 0, 'failed': 0}
nonstream_lat = []
stream_ttft = []
stream_e2e = []


def do_nonstream(conn):
    started = time.perf_counter()
    conn.request('POST', '/v1/chat/completions', nonstream_body, headers)
    response = conn.getresponse()
    payload = response.read()
    elapsed = (time.perf_counter() - started) * 1000.0
    good = response.status == 200 and bool(json.loads(payload).get('choices'))
    return good, elapsed


def do_stream(conn):
    started = time.perf_counter()
    first = None
    done = False
    chunks = 0
    conn.request('POST', '/v1/chat/completions', stream_body, headers)
    response = conn.getresponse()
    if response.status != 200:
        response.read()
        return False, 0.0, (time.perf_counter() - started) * 1000.0
    while True:
        raw = response.readline()
        if not raw:
            break
        line = raw.decode('utf-8', errors='replace').rstrip('\r\n')
        if not line.startswith('data: '):
            continue
        if first is None:
            first = time.perf_counter()
        chunks += 1
        if line[6:] == '[DONE]':
            done = True
            break
    response.read()
    ended = time.perf_counter()
    ttft = (first - started) * 1000.0 if first else 0.0
    return done and chunks >= 2 and first is not None, ttft, (ended - started) * 1000.0


def worker(worker_id):
    conn = http.client.HTTPConnection('127.0.0.1', port, timeout=10)
    n = worker_id
    try:
        while time.time() < deadline:
            is_stream = (n % 4) == 0
            try:
                if is_stream:
                    good, ttft, e2e = do_stream(conn)
                    with lock:
                        if good:
                            metrics['stream_ok'] += 1
                            stream_ttft.append(ttft)
                            stream_e2e.append(e2e)
                        else:
                            metrics['failed'] += 1
                else:
                    good, latency = do_nonstream(conn)
                    with lock:
                        if good:
                            metrics['nonstream_ok'] += 1
                            nonstream_lat.append(latency)
                        else:
                            metrics['failed'] += 1
            except Exception:
                with lock:
                    metrics['failed'] += 1
                try:
                    conn.close()
                except Exception:
                    pass
                conn = http.client.HTTPConnection('127.0.0.1', port, timeout=10)
            n += concurrency
    finally:
        conn.close()


with concurrent.futures.ThreadPoolExecutor(max_workers=concurrency) as pool:
    list(pool.map(worker, range(concurrency)))

stop_samples.set()
proxy_samples.append(resource_sample(proxy_pid))

proxy_resources = resource_summary(proxy_samples)
requests = metrics['nonstream_ok'] + metrics['stream_ok'] + metrics['failed']
summary = {
    'seconds': seconds,
    'concurrency': concurrency,
    **metrics,
    'requests': requests,
    'throughput_rps': requests / seconds,
    'nonstream_p50_ms': statistics.median(nonstream_lat) if nonstream_lat else 0.0,
    'nonstream_p99_ms': pct(nonstream_lat, 0.99),
    'stream_ttft_p50_ms': statistics.median(stream_ttft) if stream_ttft else 0.0,
    'stream_ttft_p99_ms': pct(stream_ttft, 0.99),
    'stream_e2e_p99_ms': pct(stream_e2e, 0.99),
    **proxy_resources,
}

(out / 'infergate-soak.json').write_text(json.dumps({
    'summary': summary,
    'infergate_samples': proxy_samples,
}, indent=2), encoding='utf-8')
print('INFERGATE_SOAK', json.dumps(summary, sort_keys=True))

if metrics['failed']:
    raise SystemExit('request failures observed')
if summary['rss_growth_kb'] > max_rss_growth:
    raise SystemExit(
        f"RSS growth {summary['rss_growth_kb']} KiB exceeds {max_rss_growth}"
    )
if summary['fd_growth'] > max_fd_growth:
    raise SystemExit(f"FD growth {summary['fd_growth']} exceeds {max_fd_growth}")
PY

wait "$NEBULA_PID"
if ! grep -q '^NEBULA_SOAK_OK' "$OUT/nebula-soak-harness.log"; then
    cat "$OUT/nebula-soak-harness.log" >&2
    exit 1
fi
grep '^NEBULA_SOAK_OK' "$OUT/nebula-soak-harness.log"
echo "SOAK_OK seconds=$DURATION out=$OUT"
