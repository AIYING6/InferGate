#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "infergate/http/http_message.h"
#include "infergate/http/http_parser.h"

namespace nebula::net {
class Buffer;
}

namespace infergate::http {

enum class HttpStreamParseState {
    kNeedMoreData,
    kProgress,
    kComplete,
    kError,
};

struct HttpStreamParseOutput {
    std::optional<HttpResponse> headers;
    std::vector<std::string> body_chunks;
    bool complete{false};
};

/**
 * 文件作用：
 *   增量解析 Backend 的 HTTP Response Header 和 Body，并在 chunked Body 尚未结束时
 *   立即交付已经解码出的字节，避免等待整个流式响应结束。
 */
class HttpStreamingResponseParser final {
  public:
    explicit HttpStreamingResponseParser(ParserLimits limits = {}) : limits_(limits) {}

    HttpStreamParseState parse(nebula::net::Buffer* buffer,
                               HttpStreamParseOutput* output,
                               std::string* error);
    void reset();

  private:
    enum class Phase {
        kHead,
        kContentLengthBody,
        kChunkSize,
        kChunkData,
        kChunkDataCrlf,
        kFinalCrlf,
        kComplete,
        kError,
    };

    bool parseHead(nebula::net::Buffer* buffer, HttpStreamParseOutput* output,
                   std::string* error);
    bool parseContentLengthBody(nebula::net::Buffer* buffer,
                                HttpStreamParseOutput* output);
    bool parseChunkedBody(nebula::net::Buffer* buffer,
                          HttpStreamParseOutput* output, std::string* error);
    void fail(std::string message, std::string* error);

    ParserLimits limits_;
    Phase phase_{Phase::kHead};
    std::size_t remaining_content_length_{0};
    std::size_t remaining_chunk_bytes_{0};
    std::size_t total_body_bytes_{0};
};

}  // namespace infergate::http
