# Reproducibility guide

This repository separates **implemented benchmark harnesses** from **results actually measured in the validation environment**. Do not promote a `PENDING` external result into a performance claim.

## 1. Clean build and regression

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DNEBULA_WARNINGS_AS_ERRORS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
python3 scripts/verify_release_integrity.py
```

## 2. InferGate controlled gateway baseline

Requires Nginx and the release-built mock backend/proxy.

```bash
GATEWAY_BENCH_REQUESTS=5000 \
GATEWAY_BENCH_CONCURRENCY=64 \
GATEWAY_BENCH_BACKEND_DELAY_MS=100 \
scripts/run_infergate_gateway_baseline.sh build benchmark-output/gateway-c64-d100
```

Compare direct -> backend, Nginx -> backend and InferGate -> backend under the same client workload.

## 3. Scheduler mechanism benchmark

```bash
REQUESTS=10000 scripts/run_infergate_scheduler_benchmark.sh build
```

This is a deterministic synthetic mechanism benchmark. It is not a GPU-serving result.

## 4. Real OpenAI-compatible / llama.cpp replay

Start the real backend(s) first. The harness measures client-observed streaming TTFT and E2E latency.

```bash
REAL_BENCH_MODEL='your-model-name' \
REAL_BENCH_ENDPOINTS='direct=http://127.0.0.1:8081;infergate=http://127.0.0.1:18080' \
REAL_BENCH_REQUESTS=200 \
REAL_BENCH_CONCURRENCY=8 \
scripts/run_infergate_real_backend_benchmark.sh
```

The harness does not infer GPU utilization, KV-cache residency or server-side queue time. Record those separately if the backend exposes them.

## 5. Soak / leak smoke and long-run campaign

Short validation:

```bash
SOAK_SECONDS=60 scripts/run_soak.sh build benchmark-output/soak-60s
```

Longer local campaigns:

```bash
SOAK_SECONDS=21600 scripts/run_soak.sh build benchmark-output/soak-6h
SOAK_SECONDS=86400 scripts/run_soak.sh build benchmark-output/soak-24h
```

InferGate remains live against a delayed mock backend under mixed ordinary/SSE traffic while the harness records request failures plus `/proc` RSS and FD samples. NebulaRPC joins the same window with a fault-injected pool/retry soak (connection killed every 200 calls; RSS/FD and pool/server counters sampled every 30 s after a 30 s warmup). To run the NebulaRPC soak alone:

```bash
bash scripts/run_nebula_soak.sh build benchmark-output/nebula-soak   # 30 min default
SOAK_SECONDS=3600 bash scripts/run_nebula_soak.sh build benchmark-output/nebula-soak-60m
```

A short smoke run is not equivalent to a 6h/24h stability claim.


## 6. Local concurrency gate

```bash
cmake -S . -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DNEBULA_ENABLE_TSAN=ON -DNEBULA_WARNINGS_AS_ERRORS=ON
cmake --build build-tsan --parallel
ctest --test-dir build-tsan --output-on-failure \
  -R 'nebula_(event_loop|pending_call|cancellation|worker_pool|task|service_discovery)_test|infergate_(request_context|scheduler_core|scheduler_server_reaper|non_streaming_integration|multireactor_integration|backend_connection_pool)_test'
```

The `thread-sanitizer` CI job runs this subset on every push. Rerun the command above on the target host before quoting a TSan pass count.


## 7. Historical verification snapshot (pre-split, three-project tree)

The snapshot below was recorded on the three-project tree before InferGate was split into its own repository; the counts (120 tests, 73/73) are therefore not the current repository's. The current count is whatever `ctest` reports on `main`; see the `build-and-test` job on each commit.

- GCC 14 clean Debug `-Werror` build: **PASS**; CTest: **120/120 PASS**;
- Clang 17 clean Debug `-Werror` build: **PASS**; CTest: **120/120 PASS**;
- GCC ASan+UBSan full CTest: **120/120 PASS**;
- GCC ThreadSanitizer full CTest: **120/120 PASS**;
- 10-second mixed soak: **PASS**, 0 InferGate request failures, 0 sampled
  FD growth.

The libFuzzer and coverage gates run in CI on every push; quote the CI numbers rather than the historical ones below. Likewise, a short 10-second soak is only a smoke/stability regression
check and must not be described as 6h/24h soak evidence.

`clang-tidy` and `clang-format` are not installed in this validation container.
The repository configures a production-source `clang-tidy` GitHub Actions gate;
do not describe local static analysis as passed until that CI job has actually
run on the published repository.

## 8. Turnkey external environment

For a real llama.cpp endpoint + soak setup, see [`docs/EXTERNAL_EXPERIMENTS.md`](EXTERNAL_EXPERIMENTS.md). The helper `scripts/setup_external_experiments.sh` installs/downloads the external dependencies on an internet-connected Ubuntu/WSL2 machine and writes `.external/external-experiments.env`.


## 9. POSIX shell-script modes when importing the snapshot into Git

All `scripts/*.sh` files are shipped executable in the POSIX release tree, and
Linux/WSL release hygiene treats a missing executable bit as an error. A ZIP
extracted onto Windows/NTFS may expose every shell script as a normal file even
when the ZIP carries Unix mode metadata. This is a filesystem limitation, not a
reason to commit the scripts as `100644`.

For a new Git repository created from the snapshot on Windows:

```text
git init
git add -A
python scripts/prepare_git_filemodes.py
python scripts/verify_release_integrity.py
```

`prepare_git_filemodes.py` records `100755` for every tracked `scripts/*.sh`
directly in Git's index. On Windows, `verify_release_integrity.py` validates the
Git index when a repository exists; for an unpacked non-Git tree it skips the
meaningless NTFS executable-bit check and prints the import instruction above.
On Linux/WSL it continues to validate the filesystem mode directly.

Before publishing from Windows, `git ls-files --stage -- scripts/*.sh` should
show mode `100755` for every shell script. This makes a later Linux GitHub
Actions checkout executable without a repair step.

## 10. Presentation and tooling validation

This section records validation of repository presentation, CI adapter coverage and experiment tooling rather than production C++ mechanisms. A clean GCC 14 Debug `-Werror` rebuild was completed after those changes.

The rewritten mixed-soak runner was also executed for five seconds with concurrent InferGate and NebulaRPC traffic. It reported 0 InferGate request failures and 0 final InferGate FD growth. This remains a harness smoke, not a long-duration stability claim.
