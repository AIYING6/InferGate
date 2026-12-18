#!/usr/bin/env bash
set -euo pipefail

server_path="${1:-build/debug/bin/nebula_rpc_server}"
client_path="${2:-build/debug/bin/nebula_rpc_client}"
port="${3:-18892}"

if [[ ! -x "${server_path}" ]]; then
    echo "找不到可执行的 RPC 服务端：${server_path}"
    echo "请先运行：cmake --preset debug && cmake --build --preset debug"
    exit 1
fi
if [[ ! -x "${client_path}" ]]; then
    echo "找不到可执行的 RPC 客户端：${client_path}"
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

for _ in $(seq 1 80); do
    if grep -q "NebulaRPC 示例服务已启动" "${server_log}"; then
        break
    fi
    if ! kill -0 "${server_pid}" >/dev/null 2>&1; then
        cat "${server_log}"
        echo "NebulaRPC 示例服务端启动失败。"
        exit 1
    fi
    sleep 0.05
done

client_output="$("${client_path}" 127.0.0.1 "${port}")"
echo "${client_output}"

if [[ "${client_output}" != *"真实方法调用集成演示成功"* ]]; then
    cat "${server_log}"
    echo "NebulaRPC 真实方法调用集成测试失败。"
    exit 1
fi

echo "NebulaRPC RpcServer/RpcChannel 集成演示成功。"
