#pragma once

#include <cstddef>
#include <string>

#include "infergate/http/http_message.h"

namespace nebula::net {
class Buffer;
}

namespace infergate::http {

enum class ParseState {
    kNeedMoreData,
    kComplete,
    kError,
};

struct ParserLimits {
    std::size_t max_header_bytes{32U * 1024U};
    std::size_t max_body_bytes{4U * 1024U * 1024U};
    std::size_t max_header_count{64U};
    std::size_t max_start_line_bytes{8U * 1024U};
};

class HttpRequestParser final {
  public:
    explicit HttpRequestParser(ParserLimits limits = {}) : limits_(limits) {}
    ParseState parse(nebula::net::Buffer* buffer, HttpRequest* request, std::string* error) const;

  private:
    ParserLimits limits_;
};

class HttpResponseParser final {
  public:
    explicit HttpResponseParser(ParserLimits limits = {}) : limits_(limits) {}
    ParseState parse(nebula::net::Buffer* buffer, HttpResponse* response,
                     std::string* error) const;

  private:
    ParserLimits limits_;
};

}  // namespace infergate::http
