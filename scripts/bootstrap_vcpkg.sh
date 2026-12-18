#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VCPKG_ROOT="${VCPKG_ROOT:-$ROOT/.external/vcpkg}"
VCPKG_TAG="${VCPKG_TAG:-2026.07.29}"

if [[ ! -d "$VCPKG_ROOT/.git" ]]; then
  rm -rf "$VCPKG_ROOT"
  mkdir -p "$(dirname "$VCPKG_ROOT")"
  git clone --branch "$VCPKG_TAG" --depth 1 https://github.com/microsoft/vcpkg.git "$VCPKG_ROOT"
fi

"$VCPKG_ROOT/bootstrap-vcpkg.sh" -disableMetrics
printf 'Pinned vcpkg checkout: %s\n' "$(git -C "$VCPKG_ROOT" describe --tags --always)"
printf 'Use: export VCPKG_ROOT=%q\n' "$VCPKG_ROOT"
printf 'Then: cmake --preset vcpkg-debug && cmake --build --preset vcpkg-debug\n'
