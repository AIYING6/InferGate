#!/usr/bin/env bash
# End-to-end test for infer-kv-event-adapter.
#
#   scheduler + proxy come up (no inference backend needed: this exercises
#   the LRU, not the data path)
#   -> a Python one-liner emits vLLM-shaped KVEventBatch frames to stdout
#      (hand-encoded msgpack; the fixture bytes are identical to what
#      msgspec emits for the same structs, verified in kv_events_test)
#   -> infer-kv-event-adapter reads them, calls RememberPrefixBlocks /
#      ForgetPrefixBlocks / ClearPrefixBlocks on the scheduler
#   -> the proxy's /admin/prefix/remember, /forget and /clear endpoints are
#      used as an independent oracle: if the adapter really inserted a block,
#      a remember of the same block must report remembered=0; if it really
#      cleared the backend, a remember of a previously resident block must
#      report remembered=1 again.
set -euo pipefail

SCHEDULER_BIN=${1:?缺少 infer-scheduler 路径}
PROXY_BIN=${2:?缺少 infergate-proxy 路径}
ADAPTER_BIN=${3:?缺少 infer-kv-event-adapter 路径}
SCHEDULER_PORT=${4:-19200}
PROXY_PORT=${5:-18100}

WORK_DIR=$(mktemp -d)
SCHEDULER_LOG="$WORK_DIR/scheduler.log"
PROXY_LOG="$WORK_DIR/proxy.log"
ADAPTER_LOG="$WORK_DIR/adapter.log"
CONFIG="$WORK_DIR/backends.json"

cleanup() {
    for pid in "${PROXY_PID:-}" "${SCHEDULER_PID:-}"; do
        if [[ -n "$pid" ]]; then kill "$pid" 2>/dev/null || true; fi
    done
    for pid in "${PROXY_PID:-}" "${SCHEDULER_PID:-}"; do
        if [[ -n "$pid" ]]; then wait "$pid" 2>/dev/null || true; fi
    done
    rm -rf "$WORK_DIR"
}
trap cleanup EXIT

# kv_cache_capacity_tokens must be non-zero or the LRU is disabled and
# nothing can be remembered. 16 tokens per block -> 64 blocks of capacity.
cat >"$CONFIG" <<JSON
{
  "lease_ttl_ms": 1200,
  "backends": [
    {
      "backend_id": "llama-a",
      "host": "127.0.0.1",
      "port": 19999,
      "models": ["demo-model"],
      "capacity": 1,
      "ewma_ttft_ms": 100,
      "lifecycle": "Ready",
      "health": "Healthy",
      "circuit": "Closed",
      "kv_cache_capacity_tokens": 1024
    }
  ]
}
JSON

"$SCHEDULER_BIN" "$SCHEDULER_PORT" "$CONFIG" >"$SCHEDULER_LOG" 2>&1 &
SCHEDULER_PID=$!
sleep 0.5

INFERGATE_ACCESS_LOG=console "$PROXY_BIN" "$PROXY_PORT" 127.0.0.1 "$SCHEDULER_PORT" 262144 1048576 scheduler \
    >"$PROXY_LOG" 2>&1 &
PROXY_PID=$!
sleep 1.4

# ---------------------------------------------------------------------------
# A minimal msgpack encoder for exactly the shapes vLLM publishes. This is
# NOT a general encoder; it exists so the test has no msgspec dependency.
# The byte sequences it produces are the same ones kv_events_test pins
# against real msgspec output.
# ---------------------------------------------------------------------------
python3 - <<'PY' >"$WORK_DIR/events.bin"
import struct, sys

def b(x): return x.to_bytes(1, "big")
def arr(items):
    n = len(items); body = b"".join(items)
    if n <= 15: return b(0x90 | n) + body
    return b(0xdc) + struct.pack(">H", n) + body
def mp_str(s):
    e = s.encode(); n = len(e)
    if n <= 31: return b(0xa0 | n) + e
    return b(0xd9) + b(n) + e
def mp_bin(d): return b(0xc4) + b(len(d)) + d
def mp_map(d):
    n = len(d)
    if n <= 15: head = b(0x80 | n)
    else: head = b(0xde) + struct.pack(">H", n)
    return head + b"".join(mp_str(k) + v for k, v in d.items())
def mp_int(x):
    if 0 <= x <= 127: return b(x)
    if x < 0: return b(0xd0) + struct.pack(">b", x)
    if x <= 0xff: return b(0xcc) + b(x)
    if x <= 0xffff: return b(0xcd) + struct.pack(">H", x)
    if x <= 0xffffffff: return b(0xce) + struct.pack(">I", x)
    return b(0xcf) + struct.pack(">Q", x)
def mp_f64(x): return b(0xcb) + struct.pack(">d", x)
NIL = b(0xc0)

def stored(hashes, medium="GPU", block_size=16, tokens=(1, 2, 3)):
    return mp_map({"type": mp_str("BlockStored"),
                   "block_hashes": arr([mp_bin(h) for h in hashes]),
                   "token_ids": arr([mp_int(t) for t in tokens]),
                   "block_size": mp_int(block_size),
                   **({"medium": mp_str(medium)} if medium else {})})
def removed(hashes):
    return mp_map({"type": mp_str("BlockRemoved"),
                   "block_hashes": arr([mp_bin(h) for h in hashes])})
def cleared():
    return mp_map({"type": mp_str("AllBlocksCleared")})

def frame(events, ts=1700000000.5):
    # EventBatch is array_like with omit_defaults; msgspec emits the
    # data_parallel_rank slot as nil when unset, so this is a 3-array.
    payload = arr([mp_f64(ts), arr(events), NIL])
    sys.stdout.buffer.write(struct.pack(">I", len(payload)) + payload)

sha = lambda c: bytes([c]) * 32
A, B, C = sha(0xaa), sha(0xbb), sha(0xcc)
frame([stored([A, B])])                 # batch 1: two GPU blocks -> remember
frame([stored([C], medium="CPU")])      # batch 2: offloaded -> skipped
frame([removed([B])])                   # batch 3: drop B
frame([cleared()])                      # batch 4: engine dropped everything
frame([stored([B])])                    # batch 5: LRU usable after the clear
PY

echo "=== adapter run ==="
if ! "$ADAPTER_BIN" --backend-id llama-a --scheduler "127.0.0.1:$SCHEDULER_PORT" --verbose \
        <"$WORK_DIR/events.bin" >"$ADAPTER_LOG" 2>&1; then
  echo "adapter 退出码非零" >&2
  cat "$ADAPTER_LOG" >&2
  exit 1
fi
cat "$ADAPTER_LOG"

# Adapter must have coalesced batch 1 into one remember of 2 blocks, skipped
# the CPU block, applied one forget, one clear, and re-learned after it.
grep -q 'batches=5 events_seen=5 applied=4 skipped_offloaded=1' "$ADAPTER_LOG" || {
  echo "adapter 统计不符合预期" >&2; cat "$ADAPTER_LOG" >&2; exit 1; }
grep -q 'remember backend=llama-a blocks=2 forgotten=0 remembered=2' "$ADAPTER_LOG" || {
  echo "batch 1 没有合并成一次 remember=2" >&2; cat "$ADAPTER_LOG" >&2; exit 1; }
grep -q 'forget backend=llama-a blocks=1 forgotten=1' "$ADAPTER_LOG" || {
  echo "BlockRemoved 没有产生 forgotten=1" >&2; cat "$ADAPTER_LOG" >&2; exit 1; }
# After batch 3 the LRU holds exactly A; the clear must drop it and report 1.
# No blocks= field: clear is addressed by backend, not by block list.
grep -q 'clear backend=llama-a forgotten=1 remembered=0 remaining=0' "$ADAPTER_LOG" || {
  echo "AllBlocksCleared 没有产生 forgotten=1 remaining=0" >&2; cat "$ADAPTER_LOG" >&2; exit 1; }
grep -q 'remember backend=llama-a blocks=1 forgotten=0 remembered=1' "$ADAPTER_LOG" || {
  echo "clear 后的 BlockStored 没有重新学到 B" >&2; cat "$ADAPTER_LOG" >&2; exit 1; }
if grep -q 'clear backend=llama-a blocks=' "$ADAPTER_LOG"; then
  echo "clear 行不应带 blocks= 字段" >&2; cat "$ADAPTER_LOG" >&2; exit 1; fi
echo "adapter 统计与合并行为正确"

# ---------------------------------------------------------------------------
# Independent oracle through the proxy. After the five batches the LRU holds
# exactly B (A was dropped by the clear, C was never entered). The HTTP
# endpoints answer remembered=0 only if the block is already in the LRU,
# which is exactly what a working adapter + clear produce.
# ---------------------------------------------------------------------------
python3 - "$PROXY_PORT" <<'PY'
import http.client, json, sys
port = int(sys.argv[1])
def post(path, body):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    c.request("POST", path, body=json.dumps(body).encode(), headers={"Content-Type": "application/json"})
    r = c.getresponse(); p = json.loads(r.read().decode()); c.close()
    return r.status, p
def hex64(byte):  # compressBlockHash: first 8 bytes big-endian
    return format(int.from_bytes(bytes([byte]) * 8, "big"), "016x")
A, B, C = hex64(0xaa), hex64(0xbb), hex64(0xcc)

# B was stored after the clear -> resident (remembered=0). Only B is held.
s, r = post("/admin/prefix/remember", {"backend_id": "llama-a", "blocks": [B]})
assert s == 200 and r["remembered"] == 0 and r["remaining"] == 1, (s, r)
print("post-clear block B is resident (remembered=0, remaining=1):", r)

# A survived the forget but not the clear: the adapter's clear really emptied
# the LRU, so remembering A now inserts it.
s, r = post("/admin/prefix/remember", {"backend_id": "llama-a", "blocks": [A]})
assert s == 200 and r["remembered"] == 1, (s, r)
print("pre-clear block A was dropped by the adapter clear (remembered=1 now):", r)

# C was CPU medium -> skipped, never entered the LRU.
s, r = post("/admin/prefix/remember", {"backend_id": "llama-a", "blocks": [C]})
assert s == 200 and r["remembered"] == 1, (s, r)
print("offloaded block C was correctly skipped (remembered=1 now):", r)

# HTTP clear: 3 resident blocks now (A, B, C) -> forgotten=3, then the same
# remember that used to be a hit is a miss. Replay reports 0.
s, r = post("/admin/prefix/clear", {"backend_id": "llama-a"})
assert s == 200 and r["forgotten"] == 3 and r["remembered"] == 0 and r["remaining"] == 0, (s, r)
print("HTTP clear dropped all 3 resident blocks:", r)
s, r = post("/admin/prefix/clear", {"backend_id": "llama-a"})
assert s == 200 and r["forgotten"] == 0, (s, r)
print("HTTP clear replay is idempotent (forgotten=0):", r)
s, r = post("/admin/prefix/remember", {"backend_id": "llama-a", "blocks": [B]})
assert s == 200 and r["remembered"] == 1, (s, r)
print("post-clear remember inserts again (remembered=1):", r)

# Body guard: a caller who meant forget/remember and typed /clear must get a
# 400, not a silent whole-backend wipe.
s, r = post("/admin/prefix/clear", {"backend_id": "llama-a", "blocks": [B]})
assert s == 400, (s, r)
s, r = post("/admin/prefix/clear", {"backend_id": "no-such-backend"})
assert s == 404, (s, r)
s, r = post("/admin/prefix/clear", {})
assert s == 400, (s, r)
print("HTTP clear rejects stray blocks/messages, unknown backend, missing id")
PY

echo "kv-event-adapter e2e passed"
