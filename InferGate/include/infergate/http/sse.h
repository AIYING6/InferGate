#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace infergate::http {

/**
 * 文件作用：
 *   表示和解析 Server-Sent Events（SSE）事件。
 *
 *   HTTP 长连接、文本事件流、增量解析、消息边界、有界缓冲。
 */
struct SseEvent {
    std::string event;
    std::string data;
    std::string id;
    std::optional<unsigned long long> retry_ms;
};

struct SseLimits {
    std::size_t max_buffer_bytes{512U * 1024U};
    std::size_t max_event_bytes{256U * 1024U};
    std::size_t max_line_bytes{64U * 1024U};
};

enum class SseParseState {
    kNeedMoreData,
    kProgress,
    kError,
};

class SseParser final {
  public:
    explicit SseParser(SseLimits limits = {}) : limits_(limits) {}

    SseParseState feed(std::string_view bytes, std::vector<SseEvent>* events,
                       std::string* error);
    void reset();
    [[nodiscard]] std::size_t bufferedBytes() const noexcept { return buffer_.size(); }

  private:
    bool consumeLine(std::string_view line, std::vector<SseEvent>* events,
                     std::string* error);
    bool dispatchEvent(std::vector<SseEvent>* events, std::string* error);

    SseLimits limits_;
    std::string buffer_;
    SseEvent current_;
    std::size_t current_event_bytes_{0};
    bool has_field_{false};
};

std::string serializeSseEvent(const SseEvent& event);
std::string serializeSseData(std::string_view data);

}  // namespace infergate::http
