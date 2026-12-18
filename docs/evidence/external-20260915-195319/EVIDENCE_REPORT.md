# External evidence report

Generated from raw artifacts. Missing sections remain explicitly PENDING; this file is not a substitute for the raw JSON/logs.

## Environment

- **platform**: Linux-6.18.33.2-microsoft-standard-WSL2-x86_64-with-glibc2.39
- **kernel**: Linux AIYING 6.18.33.2-microsoft-standard-WSL2 #1 SMP PREEMPT_DYNAMIC Thu Jun 18 21:54:43 UTC 2026 x86_64 x86_64 x86_64 GNU/Linux
- **cpu**: Architecture:                            x86_64 / CPU(s):                                  8 / On-line CPU(s) list:                     0-7 / Model name:                              Intel(R) Core(TM) i5-10200H CPU @ 2.40GHz / Thread(s) per core:                      2 / Core(s) per socket:                      4 / Socket(s):                               1 / NUMA node0 CPU(s):                       0-7
- **memory**: total        used        free      shared  buff/cache   available / Mem:           7.7Gi       521Mi       5.5Gi       3.5Mi       1.8Gi       7.2Gi / Swap:          2.0Gi          0B       2.0Gi
- **cxx**: c++ (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0
- **cmake**: cmake version 3.28.3
- **rocksdb_pkg_config**: 8.9.1

## MiniKV vs RocksDB

Contract: operations=100000, keys=100000, value_bytes=128, threads=8, sync=0.

| workload | MiniKV ops/s | RocksDB ops/s | MiniKV / RocksDB |
| --- | ---: | ---: | ---: |
| fillseq | 6,690.74 | 8,176.80 | 0.818 |
| fillrandom | 7,778.29 | 11,027.13 | 0.705 |
| readrandom | 173,261.54 | 394,292.70 | 0.439 |
| overwrite | 7,037.17 | 9,113.97 | 0.772 |
| scan | 64,719.30 | 221,744.88 | 0.292 |

Interpretation rule: this is a matched same-host baseline, not a claim that MiniKV should outperform RocksDB.

## Real OpenAI-compatible serving

Model: `smollm2-360m`

| endpoint | success / requests | throughput req/s | TTFT p50 ms | TTFT p95 ms | E2E p95 ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| direct | 40 / 40 | 0.51 | 383.92 | 3,152.00 | 32,112.65 |
| infergate | 39 / 40 | 1.36 | 431.63 | 767.61 | 5,299.05 |

Interpretation rule: these are client-observed TTFT/E2E measurements. Do not infer GPU-side queue, KV-cache or kernel metrics from them.

## Reliability soak

- duration: **60 s**
- requests: **28712**
- failures: **0**
- throughput: **478.53 req/s**
- stream TTFT p99: **161.01 ms**
- InferGate RSS growth: **716 KiB**
- InferGate FD growth: **0**
- MiniKV RSS growth: **15984 KiB**
- MiniKV FD growth: **3**

A resume-level long-term reliability claim requires a completed multi-hour run; short CI smoke output only validates the harness.
