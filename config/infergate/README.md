# InferGate 运行参数

## Mock Backend

```bash
infer-mock-backend [listen_port] [response_delay_ms] [forced_status_code] [first_token_ms] [token_interval_ms] [event_count]
```

| 参数 | 默认值 | 范围 | 作用 |
|---|---:|---:|---|
| `listen_port` | 9001 | 1～65535 | Backend HTTP 端口 |
| `response_delay_ms` | 0 | 0～600000 | 延迟完整响应，用于模拟慢 Backend |
| `forced_status_code` | 200 | 100～599 | 非 200 时注入 Backend 错误 |
| `first_token_ms` | 60 | 0～600000 | 流式首 token 延迟 |
| `token_interval_ms` | 30 | 0～600000 | 流式 token 间隔 |
| `event_count` | 3 | 1～10000 | 流式事件数 |

## Proxy

### 配置文件（推荐）

```bash
infergate-proxy --config config/infergate_proxy.example.json
```

所有字段均可省略，省略时使用与命令行一致的默认值。**未知字段会在启动时报错**（防止 `"backend_ports"` 这类拼写错误被静默忽略后把流量发到默认端口）。完整 schema 见 `src/proxy/proxy_config.cpp` 头部注释，示例见 `config/infergate_proxy.example.json`。

### 优先级

```
内置默认  <  --config JSON  <  位置参数  <  环境变量
```

容器里常用方式：镜像里烘焙一份 JSON，部署时用环境变量覆盖一两个字段（线程数、日志开关）。

### 位置参数（向后兼容）

```bash
infergate-proxy [listen_port] [backend_host] [backend_port]
                [stream_high_water] [stream_hard_limit]
                [direct|scheduler] [jwt_secret|-]
                [local|redis] [redis_host] [redis_port]
                [distributed_rps] [backend_timeout_ms]
                [backend_connections_per_endpoint]
```

`--config` 之后仍可跟位置参数，用于覆盖文件中的对应字段。

### 环境变量

| 变量 | 作用 |
|---|---|
| `INFERGATE_ACCESS_LOG` | `console`/`1`/`on`/`true` 打开控制台访问日志 |
| `INFERGATE_FRONTEND_IO_THREADS` | 前端 Reactor 数（默认 2） |
| `INFERGATE_BACKEND_IO_THREADS` | 后端 I/O 线程数（默认 2） |
| `INFERGATE_DRAIN_SECS` | SIGTERM 后优雅停机窗口秒数（默认 30，0 = 立即退出） |

### 探针端点

| 路径 | 语义 |
|---|---|
| `GET /healthz` | 存活探针，进程在跑就 200（drain 期间也 200） |
| `GET /readyz` | 就绪探针，drain 开始后 503 |
| `GET /metrics` | Prometheus 文本格式 |

## Scheduler

```bash
infer-scheduler [listen_port] [backends_json]
```

`backends_json` 示例见 `config/infergate_backends.json`。`lease_ttl_ms` 默认 5000，与 `SchedulerCore` 构造默认一致。
