#pragma once

#include <cstdint>
#include <string>

#include "nebula/base/status.h"

namespace nebula::rpc {

/**
 * 文件作用：
 *   定义 RPC 请求和响应 metadata 在 C++ 内存中的含义。
 *
 * Wire 兼容：
 *   字段编号与 proto/rpc_metadata.proto 完全一致，编码遵循 Protocol Buffers proto3 Wire Format。
 *   当前仓库提供自包含的轻量编解码器，避免学习者首次构建时被外部依赖阻断；
 *   后续可无缝替换为 protoc 生成类型，网络数据保持兼容。
 *
 *   Protocol Buffers、字段编号、Varint、长度分隔字段、协议演进。
 */
struct RequestMeta {
    std::string service;
    std::string method;
    std::uint32_t remaining_timeout_ms{0};
    std::string trace_id;
    bool idempotent{false};
    std::string caller;
};

struct ResponseMeta {
    base::StatusCode status_code{base::StatusCode::kOk};
    std::string error_message;
    std::uint64_t server_elapsed_us{0};
};

}  // namespace nebula::rpc
