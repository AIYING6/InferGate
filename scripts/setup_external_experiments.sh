#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
EXT=${EXTERNAL_EXPERIMENT_ROOT:-$ROOT/.external}
BUILD=${EXTERNAL_BUILD_DIR:-$ROOT/build/release}
CHECK_ONLY=0
SKIP_PACKAGES=0
SKIP_LLAMA=0
SKIP_MODEL=0
for arg in "$@"; do
  case "$arg" in
    --check-only) CHECK_ONLY=1 ;;
    --skip-packages) SKIP_PACKAGES=1 ;;
    --skip-llama) SKIP_LLAMA=1 ;;
    --skip-model) SKIP_MODEL=1 ;;
    -h|--help)
      cat <<'EOF'
Usage: scripts/setup_external_experiments.sh [options]
  --check-only      Do not install/download; only report readiness
  --skip-packages   Do not apt-install build packages
  --skip-llama      Do not download llama.cpp binary
  --skip-model      Do not download the small GGUF smoke-test model
EOF
      exit 0 ;;
    *) echo "unknown argument: $arg" >&2; exit 2 ;;
  esac
done

mkdir -p "$EXT/downloads" "$EXT/models" "$ROOT/benchmark-output"

need_cmd(){ command -v "$1" >/dev/null 2>&1; }
SUDO=()
if [[ $(id -u) -ne 0 ]]; then
  need_cmd sudo || { echo "sudo is required for package installation" >&2; exit 2; }
  SUDO=(sudo)
fi

if [[ $CHECK_ONLY -eq 0 && $SKIP_PACKAGES -eq 0 ]]; then
  if need_cmd apt-get; then
    echo "[setup] installing build dependencies"
    "${SUDO[@]}" apt-get update
    "${SUDO[@]}" apt-get install -y \
      build-essential cmake ninja-build pkg-config python3 curl ca-certificates git jq \
      libssl-dev
  else
    echo "[setup] apt-get not found. Install CMake/Ninja/C++20/pkg-config/OpenSSL manually." >&2
  fi
fi

missing=0
for cmd in cmake ninja c++ python3 curl pkg-config; do
  if need_cmd "$cmd"; then echo "[ok] $cmd=$(command -v "$cmd")"; else echo "[missing] $cmd"; missing=1; fi
done
LLAMA_TAG=${LLAMA_CPP_TAG:-b10901}
LLAMA_ASSET=${LLAMA_CPP_ASSET:-llama-b10901-bin-ubuntu-x64.tar.gz}
LLAMA_SHA256=${LLAMA_CPP_SHA256:-39f81161548723a23ae03476e7ce4b4ca86d64f6a7b417e023346680c47cf699}
LLAMA_URL=${LLAMA_CPP_URL:-https://github.com/ggml-org/llama.cpp/releases/download/${LLAMA_TAG}/${LLAMA_ASSET}}
LLAMA_DIR="$EXT/llama.cpp-$LLAMA_TAG"
LLAMA_ARCHIVE="$EXT/downloads/$LLAMA_ASSET"

arch=$(uname -m)
if [[ $SKIP_LLAMA -eq 0 && $CHECK_ONLY -eq 0 ]]; then
  if [[ "$arch" != "x86_64" && "$arch" != "amd64" ]]; then
    echo "[setup] prebuilt llama.cpp asset is x86_64; set LLAMA_CPP_URL/ASSET/SHA256 for $arch" >&2
    exit 2
  fi
  if [[ ! -f "$LLAMA_ARCHIVE" ]]; then
    echo "[download] llama.cpp $LLAMA_TAG"
    curl -fL --retry 3 --retry-delay 2 "$LLAMA_URL" -o "$LLAMA_ARCHIVE"
  fi
  echo "$LLAMA_SHA256  $LLAMA_ARCHIVE" | sha256sum -c -
  rm -rf "$LLAMA_DIR"
  mkdir -p "$LLAMA_DIR"
  tar -xzf "$LLAMA_ARCHIVE" -C "$LLAMA_DIR"
fi
LLAMA_SERVER_BIN=${LLAMA_SERVER_BIN:-$(find "$LLAMA_DIR" -type f -name 'llama-server' -perm -111 2>/dev/null | head -n1 || true)}
if [[ -n "$LLAMA_SERVER_BIN" && -x "$LLAMA_SERVER_BIN" ]]; then
  echo "[ok] llama-server=$LLAMA_SERVER_BIN"
else
  echo "[missing] llama-server; run without --skip-llama on an internet-connected Linux/WSL machine"
  missing=1
fi

MODEL_NAME=${LLAMA_MODEL_ALIAS:-smollm2-360m}
MODEL_FILE=${LLAMA_MODEL_FILE:-smollm2-360m-instruct-q4_k_m.gguf}
MODEL_PATH=${LLAMA_MODEL_PATH:-$EXT/models/$MODEL_FILE}
MODEL_URL=${LLAMA_MODEL_URL:-https://huggingface.co/mfuntowicz/SmolLM2-360M-Instruct-Q4_K_M-GGUF/resolve/main/smollm2-360m-instruct-q4_k_m.gguf?download=true}
MODEL_SHA256=${LLAMA_MODEL_SHA256:-8856952e27c65a87618f8347d1d06328c3953af04e8327b6dd1fab6670358fd0}
if [[ $SKIP_MODEL -eq 0 && $CHECK_ONLY -eq 0 ]]; then
  if [[ ! -f "$MODEL_PATH" ]]; then
    echo "[download] SmolLM2 360M Q4_K_M smoke-test model (~271 MB)"
    curl -fL --retry 3 --retry-delay 2 "$MODEL_URL" -o "$MODEL_PATH"
  fi
  echo "$MODEL_SHA256  $MODEL_PATH" | sha256sum -c -
fi
if [[ -f "$MODEL_PATH" ]]; then echo "[ok] model=$MODEL_PATH"; else echo "[missing] GGUF model"; missing=1; fi

if [[ $CHECK_ONLY -eq 0 ]]; then
  echo "[build] project release targets"
  cmake -S "$ROOT" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DNEBULA_WARNINGS_AS_ERRORS=ON
  cmake --build "$BUILD" --parallel --target infergate-proxy infer-mock-backend nebula_soak
fi

ENV_FILE="$EXT/external-experiments.env"
cat > "$ENV_FILE" <<EOF
export EXTERNAL_EXPERIMENT_ROOT='$EXT'
export EXTERNAL_BUILD_DIR='$BUILD'
export LLAMA_SERVER_BIN='$LLAMA_SERVER_BIN'
export LLAMA_MODEL_PATH='$MODEL_PATH'
export LLAMA_MODEL_ALIAS='$MODEL_NAME'
export LLAMA_DIRECT_PORT='8081'
export INFERGATE_REAL_PORT='18080'
EOF

echo "[env] $ENV_FILE"
if [[ $missing -ne 0 ]]; then
  echo "EXTERNAL_ENV_PENDING"
  [[ $CHECK_ONLY -eq 1 ]] && exit 3 || true
else
  echo "EXTERNAL_ENV_READY"
fi
