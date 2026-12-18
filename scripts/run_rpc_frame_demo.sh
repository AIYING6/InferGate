#!/usr/bin/env bash
set -euo pipefail

server_path="${1:-build/debug/bin/nebula_rpc_frame_echo_server}"
client_path="${2:-build/debug/bin/nebula_rpc_frame_echo_client}"
port="${3:-18890}"

if [[ ! -x "${server_path}" ]]; then
    echo "找不到可执行的 RPC Frame 服务端：${server_path}"
    echo "请先运行：cmake --preset debug && cmake --build --preset debug"
    exit 1
fi
if [[ ! -x "${client_path}" ]]; then
    echo "找不到可执行的 RPC Frame 客户端：${client_path}"
    exit 1
fi

server_log="$(mktemp)"
"${server_path}" "${port}" >"${server_log}" 2>&1 &
server_pid=$!

cleanup() {
    kill -INT "${server_pid}" >/dev/null 2>&1 || true
    wait "${server_pid}" >/dev/null 2>&1 || true
    rm -f "${server_log}"
}
trap cleanup EXIT

for _ in $(seq 1 50); do
    if grep -q "RPC Frame Echo Server 已启动" "${server_log}"; then
        break
    fi
    if ! kill -0 "${server_pid}" >/dev/null 2>&1; then
        cat "${server_log}"
        echo "RPC Frame 服务端启动失败。"
        exit 1
    fi
    sleep 0.05
done

client_output="$("${client_path}" 127.0.0.1 "${port}")"
echo "${client_output}"

if [[ "${client_output}" != *"共收到 3 条响应"* ]]; then
    cat "${server_log}"
    echo "RPC Frame TCP 集成测试失败。"
    exit 1
fi

echo "RPC Frame TCP 集成演示成功。"
