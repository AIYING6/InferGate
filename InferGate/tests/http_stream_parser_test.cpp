#include <cstdlib>
#include <string>

#include "infergate/http/http_message.h"
#include "infergate/http/http_stream_parser.h"
#include "nebula/net/buffer.h"
#include "test_support.h"

int main() {
    infergate::http::HttpResponse response;
    response.status_code = 200;
    response.reason = "OK";
    response.keep_alive = true;
    response.headers["content-type"] = "text/event-stream";

    const std::string body1 = "data: one\n\n";
    const std::string body2 = "data: [DONE]\n\n";
    const std::string wire = infergate::http::serializeChunkedResponseHead(response) +
                             infergate::http::serializeHttpChunk(body1) +
                             infergate::http::serializeHttpChunk(body2) +
                             infergate::http::serializeLastHttpChunk();

    infergate::http::HttpStreamingResponseParser parser;
    nebula::net::Buffer buffer;
    std::string decoded;
    bool saw_headers = false;
    bool complete = false;
    for (const char byte : wire) {
        buffer.append(&byte, 1U);
        infergate::http::HttpStreamParseOutput output;
        std::string error;
        const auto state = parser.parse(&buffer, &output, &error);
        INFERGATE_CHECK(state != infergate::http::HttpStreamParseState::kError);
        if (output.headers.has_value()) {
            saw_headers = true;
            INFERGATE_CHECK(output.headers->status_code == 200);
            INFERGATE_CHECK(infergate::http::headerValue(output.headers->headers,
                                                         "content-type") ==
                            "text/event-stream");
        }
        for (const auto& chunk : output.body_chunks) {
            decoded += chunk;
        }
        complete = complete || output.complete ||
                   state == infergate::http::HttpStreamParseState::kComplete;
    }
    INFERGATE_CHECK(saw_headers);
    INFERGATE_CHECK(complete);
    INFERGATE_CHECK(decoded == body1 + body2);
    INFERGATE_CHECK(buffer.readableBytes() == 0U);

    parser.reset();
    buffer.append("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nZZ\r\n");
    infergate::http::HttpStreamParseOutput output;
    std::string error;
    INFERGATE_CHECK(parser.parse(&buffer, &output, &error) ==
                    infergate::http::HttpStreamParseState::kError);
    INFERGATE_CHECK(!error.empty());
    return EXIT_SUCCESS;
}
