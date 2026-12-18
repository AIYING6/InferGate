#!/usr/bin/env bash
set -euo pipefail

server_path="${1:-build/debug/bin/nebula_rpc_server}"
client_path="${2:-build/debug/bin/nebula_rpc_pool_client}"
port="${3:-18896}"
config_path="${4:-config/services.json}"

for path in "${server_path}" "${client_path}"; do
    if [[ ! -x "${path}" ]]; then
        echo "找不到可执行文件：${path}"
        echo "请先运行：cmake --preset debug && cmake --build --preset debug"
        exit 1
    fi
done

runtime_config="$(mktemp --suffix=.json)"
server_log="$(mktemp)"
cleanup() {
    if [[ -n "${server_pid:-}" ]]; then
        kill -INT "${server_pid}" >/dev/null 2>&1 || true
        wait "${server_pid}" >/dev/null 2>&1 || true
    fi
    rm -f "${runtime_config}" "${server_log}"
}
trap cleanup EXIT

# 使用运行时端口生成配置，避免测试端口和仓库示例端口互相影响。
sed -E "s/\"port\": [0-9]+/\"port\": ${port}/" "${config_path}" >"${runtime_config}"

"${server_path}" "${port}" >"${server_log}" 2>&1 &
server_pid=$!

for _ in $(seq 1 100); do
    if grep -q "NebulaRPC 示例服务已启动" "${server_log}"; then
        break
    fi
    if ! kill -0 "${server_pid}" >/dev/null 2>&1; then
        cat "${server_log}"
        echo "RPC 服务端启动失败。"
        exit 1
    fi
    sleep 0.05
done

client_output="$("${client_path}" "${runtime_config}")"
echo "${client_output}"
if [[ "${client_output}" != *"连接池与服务发现集成演示成功"* ]]; then
    cat "${server_log}"
    echo "连接池与服务发现集成演示失败。"
    exit 1
fi
