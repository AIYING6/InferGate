#!/usr/bin/env bash
set -euo pipefail

preset="${1:-debug}"
project_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${project_root}"

ctest --preset "${preset}"
