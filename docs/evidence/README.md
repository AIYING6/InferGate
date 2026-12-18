# Curated external evidence snapshots

This directory contains small, reviewable evidence summaries that are suitable for source control.
Generated benchmark working directories and large raw logs remain outside the release tree.

## 2026-09-15 external smoke

- Curated report: [`external-20260915-195319/EVIDENCE_REPORT.md`](external-20260915-195319/EVIDENCE_REPORT.md)
- Original generated path: `benchmark-output/external-20260915-195319/EVIDENCE_REPORT.md`
- Scope (recorded on the pre-split three-project tree): same-host MiniKV/RocksDB baseline, real llama.cpp protocol-path smoke, and 60-second reliability soak.
- Raw JSON/logs are not included in this release snapshot. The report itself explicitly remains subordinate to the raw artifacts produced by the harness.

Claim boundaries:

- The llama.cpp measurements are client-observed end-to-end protocol-path results, not GPU, kernel, KV-cache, or model-compute acceleration claims.
- The 60-second soak validates the harness and short-run resource behavior only; it is not a 6h/24h reliability claim.

## 2026-12-17 NebulaRPC verification

- Report: [`nebula-rpc-verification-2026-12-17.md`](nebula-rpc-verification-2026-12-17.md)
- Scope (pre-split three-project tree counts): full Debug `ctest` (136/136), ASan+UBSan RPC+InferGate subset (62/62), TSan RPC+InferGate subset (43/43), repeated stress loops, and a 60-second libFuzzer codec run (5.28M executions, no crashes).
- Claim boundaries: snapshot on a shared WSL2 host, not a production-stability claim; benchmark numbers are referenced from `docs/BENCHMARK_RESULTS.md` where the shared-host spread is explained. The 30-minute pool/retry soak is recorded separately below.

## 2026-12-17 NebulaRPC 30-minute soak

- Report: [`nebula-rpc-soak-20261217/EVIDENCE_REPORT.md`](nebula-rpc-soak-20261217/EVIDENCE_REPORT.md)
- Raw artifacts in this snapshot: `summary.json`, `samples.jsonl` (61 samples at 30 s intervals), plus `prefix_failure_summary.json` and `prefix_failure_messages.txt` from the pre-fix run.
- Scope: one 30-minute `nebula_soak` run — one shared `RpcConnectionPool` with idempotent retries, 4 caller threads, a forced connection close every 200 server calls. Pre-fix run: 16,336,472 calls, 6 failures (found two retry/connect-wait defects, both fixed with a regression test); post-fix run: 16,074,260 calls, 80,926 injected kills, 0 failures, RSS +124 KiB and FDs +2 over the 30 s warmup baseline, server active calls 0 at exit.
- Claim boundaries: single shared WSL2 host, loopback, pool/retry path only; 30 minutes is not a 6h/24h stability claim, and throughput is host-dependent. Raw per-kill logs remain outside the repository.
