#!/usr/bin/env bash
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
BUILD=${BUILD_DIR:-$ROOT/build/quickstart}
BUILD_TYPE=${BUILD_TYPE:-Debug}
JOBS=${BUILD_JOBS:-4}

command -v cmake >/dev/null 2>&1 || { echo "cmake is required" >&2; exit 2; }
command -v ninja >/dev/null 2>&1 || { echo "ninja is required" >&2; exit 2; }

cmake -S "$ROOT" -B "$BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DNEBULA_WARNINGS_AS_ERRORS=ON
cmake --build "$BUILD" --parallel "$JOBS"
ctest --test-dir "$BUILD" --output-on-failure
python3 "$ROOT/scripts/verify_release_integrity.py"

echo "QUICKSTART_OK build=$BUILD type=$BUILD_TYPE"
