#pragma once

#include <string>
#include <string_view>

namespace nebula::base {

/**
 * @brief 框架统一状态码。
 *
 * 第一阶段只使用其中一部分。完整 RPC 阶段会让客户端、服务端和网关共享同一套错误语义。
 */
enum class StatusCode {
    kOk = 0,
    kInvalidArgument,
    kNotFound,
    kResourceExhausted,
    kDeadlineExceeded,
    kCancelled,
    kUnavailable,
    kInternal,
    kUnimplemented,
    kProtocolError,
};

std::string_view statusCodeName(StatusCode code) noexcept;

class Status {
  public:
    Status() noexcept = default;
    Status(StatusCode code, std::string message);

    [[nodiscard]] static Status okStatus() noexcept { return {}; }

    [[nodiscard]] bool ok() const noexcept { return code_ == StatusCode::kOk; }
    [[nodiscard]] StatusCode code() const noexcept { return code_; }
    [[nodiscard]] const std::string& message() const noexcept { return message_; }
    [[nodiscard]] std::string toString() const;

  private:
    StatusCode code_{StatusCode::kOk};
    std::string message_;
};

}  // namespace nebula::base
