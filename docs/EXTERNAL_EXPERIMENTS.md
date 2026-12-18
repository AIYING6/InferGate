# External experiment execution


## Bundled smoke snapshot

A curated copy of the completed 2026-09-15 smoke report is at [`docs/evidence/external-20260915-195319/EVIDENCE_REPORT.md`](evidence/external-20260915-195319/EVIDENCE_REPORT.md). The original generated location was `benchmark-output/external-20260915-195319/EVIDENCE_REPORT.md`.

That smoke completed a real CPU llama.cpp direct-vs-InferGate protocol-path run and a 60-second soak. Raw JSON/logs are intentionally not copied into the source release. A NebulaRPC 30-minute fault-injected soak (2026-12-17) has completed since; see `docs/evidence/README.md`. A 24-hour campaign and any GPU-serving claim remain separate follow-up work.

This guide closes the two evidence gaps that cannot be produced by mock-only CI: a real OpenAI-compatible llama.cpp replay and a 6h/24h soak campaign.

## 1. Prepare an Ubuntu/WSL2 machine

Recommended: Ubuntu 24.04/26.04 or Debian 13, x86_64, at least 8 GB RAM and 5 GB free disk. Internet access to Debian/Ubuntu mirrors, GitHub and Hugging Face is required.

```bash
cd /path/to/infergate
scripts/setup_external_experiments.sh
source .external/external-experiments.env
```

The setup script installs the build toolchain, builds the project benchmark targets, downloads the pinned llama.cpp Ubuntu x64 binary, verifies its SHA-256, downloads a small SmolLM2-360M Q4_K_M GGUF smoke-test model and verifies that file as well.

If the machine already has dependencies, run `scripts/setup_external_experiments.sh --check-only`.

## 2. Run a real llama.cpp endpoint

One-command direct-vs-InferGate measurement:

```bash
REAL_BENCH_REQUESTS=100 \
REAL_BENCH_CONCURRENCY=4 \
scripts/run_real_llama_end_to_end.sh
```

The script starts llama.cpp on `127.0.0.1:8081`, starts InferGate on `127.0.0.1:18080`, then measures client-observed streaming TTFT and E2E for both paths using the same model and request workload. Results are written under `benchmark-output/real-serving/`.

The bundled 360M model is intentionally small so CPU-only WSL can validate the real protocol path. For GPU-serving claims, replace `LLAMA_MODEL_PATH` with the model actually used on your GPU machine and rerun the same harness.

## 3. Run soak

Smoke:

```bash
SOAK_SECONDS=60 scripts/run_soak.sh build/release benchmark-output/soak-60s
```

Six hours:

```bash
SOAK_SECONDS=21600 scripts/run_soak.sh build/release benchmark-output/soak-6h
```

Twenty-four hours:

```bash
SOAK_SECONDS=86400 scripts/run_soak.sh build/release benchmark-output/soak-24h
```

For an unattended WSL/Linux run, use `tmux` so the experiment survives terminal disconnects:

```bash
tmux new -s cpp-soak
SOAK_SECONDS=21600 scripts/run_soak.sh build/release benchmark-output/soak-6h
# Ctrl-b d to detach; later: tmux attach -t cpp-soak
```

The NebulaRPC pool/retry soak runs standalone with `bash scripts/run_nebula_soak.sh build/release benchmark-output/nebula-soak` (30 minutes by default, `SOAK_SECONDS=3600` for 60 minutes) and is also included in the mixed harness above.

Do not describe a short smoke as a 6h/24h result.

## 4. Run all smoke-grade external experiments

```bash
scripts/run_external_experiment_suite.sh
```

The suite uses a real small llama.cpp model and a 60-second soak by default. Set `SOAK_SECONDS=21600` only when you actually intend to keep the process running for six hours.

## Evidence retention

Each external run writes machine/environment metadata and raw summaries into `benchmark-output/`. Keep the small JSON/CSV summaries; large logs do not need to be committed to the source repository.

## 5. Render one evidence report

`run_external_experiment_suite.sh` now renders the raw JSON artifacts into a single reviewable Markdown file without inventing missing measurements:

```bash
python3 scripts/render_external_results.py benchmark-output/external-YYYYMMDD-HHMMSS
```

The generated `EVIDENCE_REPORT.md` keeps absent campaigns explicitly marked `PENDING`. Keep the raw JSON beside the report; the Markdown summary is for review, not a replacement for raw evidence.

The soak JSON records resource samples for the InferGate proxy and the NebulaRPC soak process. InferGate RSS/FD growth remains a pass/fail gate.
