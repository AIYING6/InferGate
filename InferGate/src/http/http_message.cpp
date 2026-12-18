#include "infergate/http/http_message.h"

#include <cctype>
#include <sstream>

namespace infergate::http {

std::string toLowerAscii(std::string_view text) {
    std::string output;
    output.reserve(text.size());
    for (const char raw : text) {
        const auto ch = static_cast<unsigned char>(raw);
        output.push_back(static_cast<char>(std::tolower(ch)));
    }
    return output;
}

std::string contentTypeWithoutParameters(std::string_view value) {
    const std::size_t semicolon = value.find(';');
    return toLowerAscii(value.substr(0, semicolon));
}

std::string_view headerValue(const HeaderMap& headers, std::string_view name) noexcept {
    const auto iterator = headers.find(toLowerAscii(name));
    return iterator == headers.end() ? std::string_view{} : std::string_view(iterator->second);
}

std::string reasonPhrase(int status_code) {
    switch (status_code) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 402: return "Payment Required";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 406: return "Not Acceptable";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 415: return "Unsupported Media Type";
        case 422: return "Unprocessable Entity";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default: return "Unknown";
    }
}

std::string serializeRequest(const HttpRequest& request) {
    std::ostringstream stream;
    stream << request.method << ' ' << request.path << ' ' << request.version << "\r\n";
    HeaderMap headers = request.headers;
    headers["content-length"] = std::to_string(request.body.size());
    headers["connection"] = request.keep_alive ? "keep-alive" : "close";
    for (const auto& [name, value] : headers) {
        stream << name << ": " << value << "\r\n";
    }
    stream << "\r\n" << request.body;
    return stream.str();
}

std::string serializeResponse(const HttpResponse& response) {
    std::ostringstream stream;
    const std::string reason = response.reason.empty() ? reasonPhrase(response.status_code)
                                                       : response.reason;
    stream << response.version << ' ' << response.status_code << ' ' << reason << "\r\n";
    HeaderMap headers = response.headers;
    headers["content-length"] = std::to_string(response.body.size());
    headers["connection"] = response.keep_alive ? "keep-alive" : "close";
    for (const auto& [name, value] : headers) {
        stream << name << ": " << value << "\r\n";
    }
    stream << "\r\n" << response.body;
    return stream.str();
}


std::string serializeChunkedResponseHead(const HttpResponse& response) {
    std::ostringstream stream;
    const std::string reason = response.reason.empty() ? reasonPhrase(response.status_code)
                                                       : response.reason;
    stream << response.version << ' ' << response.status_code << ' ' << reason << "\r\n";
    HeaderMap headers = response.headers;
    headers.erase("content-length");
    headers["transfer-encoding"] = "chunked";
    headers["connection"] = response.keep_alive ? "keep-alive" : "close";
    for (const auto& [name, value] : headers) {
        stream << name << ": " << value << "\r\n";
    }
    stream << "\r\n";
    return stream.str();
}

std::string serializeHttpChunk(std::string_view data) {
    std::ostringstream stream;
    stream << std::hex << data.size() << "\r\n";
    stream.write(data.data(), static_cast<std::streamsize>(data.size()));
    stream << "\r\n";
    return stream.str();
}

std::string serializeLastHttpChunk() { return "0\r\n\r\n"; }

}  // namespace infergate::http
