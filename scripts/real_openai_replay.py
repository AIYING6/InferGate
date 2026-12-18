#!/usr/bin/env python3
"""Replay a deterministic OpenAI-compatible streaming workload.

This harness measures client-observed TTFT and end-to-end latency. It is intended
for real llama.cpp/vLLM/OpenAI-compatible endpoints. It does not infer GPU-side
metrics and does not claim scheduler causality unless the compared endpoints are
configured with controlled scheduling policies.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import http.client
import json
import math
import statistics
import time
import urllib.parse
from dataclasses import dataclass

PREFIXES = [
    "You are a systems engineer reviewing a C++ inference gateway. ",
    "You are a storage engineer reviewing an LSM-tree implementation. ",
    "You are an SRE investigating tail latency in an inference service. ",
    "You are a performance engineer analyzing cache contention. ",
]

@dataclass
class Endpoint:
    name: str
    url: str


def percentile(values, q):
    if not values:
        return 0.0
    values = sorted(values)
    i = min(len(values) - 1, max(0, math.ceil(q * len(values)) - 1))
    return values[i]


def parse_endpoint(raw: str) -> Endpoint:
    if '=' not in raw:
        raise ValueError("endpoint must be NAME=URL")
    name, url = raw.split('=', 1)
    return Endpoint(name.strip(), url.strip())


def request_one(endpoint: Endpoint, model: str, index: int, api_key: str | None, timeout: float):
    parsed = urllib.parse.urlsplit(endpoint.url)
    if parsed.scheme != 'http':
        raise ValueError("stdlib harness currently supports http:// endpoints; place TLS behind a local proxy if needed")
    path = parsed.path.rstrip('/')
    if not path.endswith('/v1/chat/completions'):
        path += '/v1/chat/completions'
    prompt = PREFIXES[index % len(PREFIXES)] + f"Request id {index}. Give a concise technical answer."
    body = json.dumps({
        'model': model,
        'messages': [{'role': 'user', 'content': prompt}],
        'stream': True,
        'max_tokens': 64,
        'temperature': 0,
    }, separators=(',', ':')).encode()
    headers = {'Content-Type': 'application/json', 'Connection': 'keep-alive'}
    if api_key:
        headers['Authorization'] = f'Bearer {api_key}'
    port = parsed.port or 80
    conn = http.client.HTTPConnection(parsed.hostname, port, timeout=timeout)
    started = time.perf_counter()
    ttft = None
    status = 0
    chunks = 0
    try:
        conn.request('POST', path, body=body, headers=headers)
        response = conn.getresponse()
        status = response.status
        if status != 200:
            response.read()
            return {'ok': False, 'status': status, 'ttft_ms': None, 'e2e_ms': (time.perf_counter()-started)*1000}
        while True:
            line = response.readline()
            if not line:
                break
            line = line.strip()
            if not line.startswith(b'data:'):
                continue
            payload = line[5:].strip()
            if payload == b'[DONE]':
                break
            try:
                obj = json.loads(payload)
            except json.JSONDecodeError:
                continue
            choices = obj.get('choices') or []
            if choices:
                delta = choices[0].get('delta') or {}
                content = delta.get('content')
                if content:
                    chunks += 1
                    if ttft is None:
                        ttft = (time.perf_counter() - started) * 1000
        e2e = (time.perf_counter() - started) * 1000
        return {'ok': ttft is not None, 'status': status, 'ttft_ms': ttft, 'e2e_ms': e2e, 'chunks': chunks}
    finally:
        conn.close()


def run(endpoint, model, requests, concurrency, api_key, timeout):
    started = time.perf_counter()
    with concurrent.futures.ThreadPoolExecutor(max_workers=concurrency) as pool:
        results = list(pool.map(lambda i: request_one(endpoint, model, i, api_key, timeout), range(requests)))
    elapsed = time.perf_counter() - started
    good = [r for r in results if r['ok']]
    ttft = [r['ttft_ms'] for r in good]
    e2e = [r['e2e_ms'] for r in good]
    return {
        'endpoint': endpoint.name,
        'url': endpoint.url,
        'requests': requests,
        'concurrency': concurrency,
        'success': len(good),
        'failed': requests - len(good),
        'throughput_rps': requests / elapsed,
        'ttft_ms': {'p50': percentile(ttft,.50), 'p95': percentile(ttft,.95), 'p99': percentile(ttft,.99), 'mean': statistics.fmean(ttft) if ttft else 0},
        'e2e_ms': {'p50': percentile(e2e,.50), 'p95': percentile(e2e,.95), 'p99': percentile(e2e,.99), 'mean': statistics.fmean(e2e) if e2e else 0},
    }


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--endpoint', action='append', required=True, help='NAME=http://host:port or NAME=http://host:port/v1/chat/completions')
    p.add_argument('--model', required=True)
    p.add_argument('--requests', type=int, default=100)
    p.add_argument('--concurrency', type=int, default=4)
    p.add_argument('--api-key', default='')
    p.add_argument('--timeout', type=float, default=120)
    p.add_argument('--output', default='')
    a = p.parse_args()
    if a.requests <= 0 or a.concurrency <= 0:
        p.error('requests/concurrency must be positive')
    endpoints = [parse_endpoint(v) for v in a.endpoint]
    summary = {
        'note': 'Real OpenAI-compatible streaming replay. Client-observed TTFT/E2E only; no GPU-side metric is inferred.',
        'model': a.model,
        'results': [run(e, a.model, a.requests, a.concurrency, a.api_key or None, a.timeout) for e in endpoints],
    }
    print(json.dumps(summary, indent=2))
    if a.output:
        from pathlib import Path
        Path(a.output).parent.mkdir(parents=True, exist_ok=True)
        Path(a.output).write_text(json.dumps(summary, indent=2), encoding='utf-8')
    if any(r['failed'] for r in summary['results']):
        raise SystemExit(1)

if __name__ == '__main__':
    main()
