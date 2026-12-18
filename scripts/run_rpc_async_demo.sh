#!/usr/bin/env bash
set -euo pipefail

server_path="${1:-build/debug/bin/nebula_rpc_async_server}"
client_path="${2:-build/debug/bin/nebula_rpc_async_client}"
port="${3:-18895}"

if [[ ! -x "${server_path}" || ! -x "${client_path}" ]]; then
    echo "找不到异步 RPC 示例程序，请先完成构建。"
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
    if grep -q "异步/协程示例服务已启动" "${server_log}"; then
        break
    fi
    if ! kill -0 "${server_pid}" >/dev/null 2>&1; then
        cat "${server_log}"
        echo "异步 RPC 服务端启动失败。"
        exit 1
    fi
    sleep 0.05
done

client_output="$("${client_path}" 127.0.0.1 "${port}")"
echo "${client_output}"

if [[ "${client_output}" != *"Deadline/CANCEL/Worker/协程集成演示成功"* ]]; then
    cat "${server_log}"
    echo "异步 RPC 集成测试失败。"
    exit 1
fi

for _ in $(seq 1 40); do
    if grep -q "服务端业务观察到取消" "${server_log}"; then
        break
    fi
    sleep 0.05
done

if ! grep -q "服务端业务观察到取消" "${server_log}"; then
    cat "${server_log}"
    echo "服务端业务没有观察到协作式取消。"
    exit 1
fi

echo "NebulaRPC 第四阶段真实 TCP 集成演示成功。"
