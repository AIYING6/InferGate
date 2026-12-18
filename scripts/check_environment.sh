#!/usr/bin/env bash
set -euo pipefail

check_command() {
    local command_name="$1"
    local help_text="$2"
    if ! command -v "${command_name}" >/dev/null 2>&1; then
        echo "[缺少] ${command_name}"
        echo "       ${help_text}"
        return 1
    fi
    echo "[正常] ${command_name}: $(command -v "${command_name}")"
}

failed=0
check_command cmake "Ubuntu 可执行：sudo apt install cmake" || failed=1
check_command ninja "Ubuntu 可执行：sudo apt install ninja-build" || failed=1
check_command g++ "Ubuntu 可执行：sudo apt install g++" || failed=1
check_command ctest "通常随 CMake 安装" || failed=1

if [[ "${failed}" -ne 0 ]]; then
    echo
    echo "环境检查未通过，请先安装缺少的软件。"
    exit 1
fi

echo
echo "版本信息："
cmake --version | head -n 1
g++ --version | head -n 1
ninja --version

echo
echo "基础构建环境检查通过。"
