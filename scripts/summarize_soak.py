#!/usr/bin/env python3
"""Render an InferGate soak summary (infergate-soak.json) as a Markdown table.

Used by the weekly-soak CI job to put the headline numbers into the GitHub step
summary so a trend can be read without downloading the artifact.
"""
import json
import sys


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: summarize_soak.py <path-to-infergate-soak.json>", file=sys.stderr)
        return 2
    try:
        with open(sys.argv[1], encoding="utf-8") as handle:
            summary = json.load(handle)["summary"]
    except (OSError, KeyError, ValueError) as error:
        print(f"soak summary missing or unreadable: {error}", file=sys.stderr)
        return 1

    rows = [
        ("requests", f"{summary['requests']}"),
        ("failed", f"{summary['failed']}"),
        ("throughput", f"{summary['throughput_rps']:.1f} req/s"),
        ("non-stream p99", f"{summary['nonstream_p99_ms']:.1f} ms"),
        ("SSE TTFT p99", f"{summary['stream_ttft_p99_ms']:.1f} ms"),
        ("SSE E2E p99", f"{summary['stream_e2e_p99_ms']:.1f} ms"),
        ("RSS growth", f"{summary['rss_growth_kb']} KiB"),
        ("FD growth", f"{summary['fd_growth']}"),
    ]
    print("| metric | value |")
    print("| --- | ---: |")
    for name, value in rows:
        print(f"| {name} | {value} |")
    return 0


if __name__ == "__main__":
    sys.exit(main())
