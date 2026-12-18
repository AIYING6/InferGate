#pragma once

#include <map>
#include <string>
#include <string_view>

namespace infergate::http {

using HeaderMap = std::map<std::string, std::string, std::less<>>;

struct HttpRequest {
    std::string method;
    std::string path;
    std::string version{"HTTP/1.1"};
    HeaderMap headers;
    std::string body;
    bool keep_alive{true};
};

struct HttpResponse {
    std::string version{"HTTP/1.1"};
    int status_code{200};
    std::string reason{"OK"};
    HeaderMap headers;
    std::string body;
    bool keep_alive{true};
};

std::string toLowerAscii(std::string_view text);
// Returns the lower-cased media type with any parameters stripped, e.g.
// "text/event-stream; charset=utf-8" -> "text/event-stream".
std::string contentTypeWithoutParameters(std::string_view value);
std::string_view headerValue(const HeaderMap& headers, std::string_view name) noexcept;
std::string serializeRequest(const HttpRequest& request);
std::string serializeResponse(const HttpResponse& response);
std::string serializeChunkedResponseHead(const HttpResponse& response);
std::string serializeHttpChunk(std::string_view data);
std::string serializeLastHttpChunk();
std::string reasonPhrase(int status_code);

}  // namespace infergate::http
