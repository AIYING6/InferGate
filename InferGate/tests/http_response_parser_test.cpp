#include <cstdlib>
#include <string>

#include "infergate/http/http_message.h"
#include "infergate/http/http_parser.h"
#include "nebula/net/buffer.h"
#include "test_support.h"

int main() {
    infergate::http::HttpResponseParser parser;
    infergate::http::HttpResponse response;
    std::string error;

    nebula::net::Buffer content_length;
    content_length.append(
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 7\r\n\r\n"
        "{\"a\":1}");
    INFERGATE_CHECK(parser.parse(&content_length, &response, &error) ==
                    infergate::http::ParseState::kComplete);
    INFERGATE_CHECK(response.status_code == 200);
    INFERGATE_CHECK(response.body == "{\"a\":1}");

    nebula::net::Buffer chunked;
    chunked.append(
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
        "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n");
    INFERGATE_CHECK(parser.parse(&chunked, &response, &error) ==
                    infergate::http::ParseState::kComplete);
    INFERGATE_CHECK(response.body == "hello world");

    // Media-type normalisation used by the proxy to accept/reject backend and
    // client Content-Type headers regardless of parameters or casing.
    using infergate::http::contentTypeWithoutParameters;
    INFERGATE_CHECK(contentTypeWithoutParameters("text/event-stream; charset=utf-8") ==
                    "text/event-stream");
    INFERGATE_CHECK(contentTypeWithoutParameters("Application/JSON") == "application/json");
    INFERGATE_CHECK(contentTypeWithoutParameters("application/json;charset=UTF-8") ==
                    "application/json");
    INFERGATE_CHECK(contentTypeWithoutParameters("").empty());

    // reasonPhrase must cover the codes the proxy can now pass through from a
    // backend so the status line is well-formed for every forwarded code.
    INFERGATE_CHECK(infergate::http::reasonPhrase(429) == "Too Many Requests");
    INFERGATE_CHECK(infergate::http::reasonPhrase(404) == "Not Found");
    INFERGATE_CHECK(infergate::http::reasonPhrase(422) == "Unprocessable Entity");
    INFERGATE_CHECK(infergate::http::reasonPhrase(503) == "Service Unavailable");
    return EXIT_SUCCESS;
}
