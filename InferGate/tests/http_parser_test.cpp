#include <cstdlib>
#include <string>

#include "infergate/http/http_parser.h"
#include "nebula/net/buffer.h"
#include "test_support.h"

int main() {
    infergate::http::HttpRequestParser parser;
    nebula::net::Buffer buffer;
    const std::string request_text =
        "POST /v1/chat/completions HTTP/1.1\r\n"
        "Host: 127.0.0.1:8080\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: 16\r\n"
        "Connection: keep-alive\r\n\r\n"
        "{\"model\":\"demo\"}";

    buffer.append(request_text.substr(0, 21));
    infergate::http::HttpRequest request;
    std::string error;
    INFERGATE_CHECK(parser.parse(&buffer, &request, &error) ==
                    infergate::http::ParseState::kNeedMoreData);
    INFERGATE_CHECK(buffer.readableBytes() == 21U);

    buffer.append(request_text.substr(21));
    INFERGATE_CHECK(parser.parse(&buffer, &request, &error) ==
                    infergate::http::ParseState::kComplete);
    INFERGATE_CHECK(request.method == "POST");
    INFERGATE_CHECK(request.path == "/v1/chat/completions");
    INFERGATE_CHECK(request.body == "{\"model\":\"demo\"}");
    INFERGATE_CHECK(request.keep_alive);
    INFERGATE_CHECK(buffer.readableBytes() == 0U);

    nebula::net::Buffer malformed;
    malformed.append("POST / HTTP/1.1\r\nBadHeader\r\n\r\n");
    INFERGATE_CHECK(parser.parse(&malformed, &request, &error) ==
                    infergate::http::ParseState::kError);
    INFERGATE_CHECK(!error.empty());

    infergate::http::ParserLimits small_limits;
    small_limits.max_body_bytes = 4U;
    infergate::http::HttpRequestParser small_parser(small_limits);
    nebula::net::Buffer oversized;
    oversized.append("POST / HTTP/1.1\r\nContent-Length: 5\r\n\r\n12345");
    INFERGATE_CHECK(small_parser.parse(&oversized, &request, &error) ==
                    infergate::http::ParseState::kError);
    return EXIT_SUCCESS;
}
