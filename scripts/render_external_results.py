#!/usr/bin/env python3
"""Render external benchmark artifacts into one reviewable Markdown evidence report.

The renderer does not invent missing measurements. A section is marked PENDING
when its expected artifact is absent.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
from typing import Any


def load_json(path: Path) -> dict[str, Any] | None:
    if not path.is_file():
        return None
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return None
    return value if isinstance(value, dict) else None


def fnum(value: Any, digits: int = 2) -> str:
    try:
        return f"{float(value):,.{digits}f}"
    except (TypeError, ValueError):
        return "n/a"


def render_environment(env: dict[str, Any] | None) -> list[str]:
    lines = ["## Environment", ""]
    if not env:
        return lines + ["PENDING: `environment.json` was not found.", ""]
    for key in ("platform", "kernel", "cpu", "memory", "cxx", "cmake", "git_commit"):
        value = env.get(key)
        if value:
            compact = str(value).replace("\n", " / ")
            lines.append(f"- **{key}**: {compact}")
    lines.append("")
    return lines


def render_real_serving(data: dict[str, Any] | None) -> list[str]:
    lines = ["## Real OpenAI-compatible serving", ""]
    if not data:
        return lines + ["PENDING: real-serving summary was not found.", ""]
    lines.append(f"Model: `{data.get('model', 'unknown')}`")
    lines.extend([
        "",
        "| endpoint | success / requests | throughput req/s | TTFT p50 ms | TTFT p95 ms | E2E p95 ms |",
        "| --- | ---: | ---: | ---: | ---: | ---: |",
    ])
    for result in data.get("results", []):
        ttft = result.get("ttft_ms", {})
        e2e = result.get("e2e_ms", {})
        lines.append(
            f"| {result.get('endpoint', 'unknown')} | "
            f"{result.get('success', 'n/a')} / {result.get('requests', 'n/a')} | "
            f"{fnum(result.get('throughput_rps'))} | {fnum(ttft.get('p50'))} | "
            f"{fnum(ttft.get('p95'))} | {fnum(e2e.get('p95'))} |"
        )
    lines.extend([
        "",
        "Interpretation rule: these are client-observed TTFT/E2E measurements. Do not infer GPU-side queue, KV-cache or kernel metrics from them.",
        "",
    ])
    return lines


def render_soak(data: dict[str, Any] | None) -> list[str]:
    lines = ["## Reliability soak", ""]
    if not data:
        return lines + ["PENDING: InferGate soak summary was not found.", ""]
    summary = data.get("summary", {})
    lines.extend([
        f"- duration: **{summary.get('seconds', 'n/a')} s**",
        f"- requests: **{summary.get('requests', 'n/a')}**",
        f"- failures: **{summary.get('failed', 'n/a')}**",
        f"- throughput: **{fnum(summary.get('throughput_rps'))} req/s**",
        f"- stream TTFT p99: **{fnum(summary.get('stream_ttft_p99_ms'))} ms**",
        f"- InferGate RSS growth: **{summary.get('rss_growth_kb', 'n/a')} KiB**",
        f"- InferGate FD growth: **{summary.get('fd_growth', 'n/a')}**",
    ])
    lines.extend([
        "",
        "A long-term reliability claim requires a completed multi-hour run; short CI smoke output only validates the harness.",
        "",
    ])
    return lines


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("experiment_dir", help="directory produced by run_external_experiment_suite.sh")
    parser.add_argument("--output", default="", help="default: <experiment_dir>/EVIDENCE_REPORT.md")
    args = parser.parse_args()

    base = Path(args.experiment_dir).resolve()
    output = Path(args.output).resolve() if args.output else base / "EVIDENCE_REPORT.md"

    env = load_json(base / "environment.json")
    real = load_json(base / "real-serving" / "summary.json")
    soak = load_json(base / "soak" / "infergate-soak.json")

    lines = [
        "# External evidence report",
        "",
        "Generated from raw artifacts. Missing sections remain explicitly PENDING; this file is not a substitute for the raw JSON/logs.",
        "",
    ]
    lines += render_environment(env)
    lines += render_real_serving(real)
    lines += render_soak(soak)

    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text("\n".join(lines).rstrip() + "\n", encoding="utf-8")
    print(output)


if __name__ == "__main__":
    main()
