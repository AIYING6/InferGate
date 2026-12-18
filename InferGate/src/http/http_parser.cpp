#include "infergate/http/http_parser.h"

#include <charconv>
#include <cctype>
#include <cstdint>
#include <limits>
#include <optional>
#include <sstream>
#include <string_view>

#include "nebula/net/buffer.h"

namespace infergate::http {
namespace {

struct ParsedHead {
    std::string start_line;
    HeaderMap headers;
    std::size_t content_length{0};
    bool chunked{false};
    bool keep_alive{true};
    std::size_t head_bytes{0};
};

std::string trim(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t')) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && (text[end - 1U] == ' ' || text[end - 1U] == '\t')) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

bool parseUnsigned(std::string_view text, std::size_t* value) {
    if (text.empty()) {
        return false;
    }
    std::uint64_t parsed = 0;
    const auto [pointer, error] =
        std::from_chars(text.data(), text.data() + static_cast<std::ptrdiff_t>(text.size()), parsed);
    if (error != std::errc{} ||
        pointer != text.data() + static_cast<std::ptrdiff_t>(text.size()) ||
        parsed > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
        return false;
    }
    *value = static_cast<std::size_t>(parsed);
    return true;
}

ParseState parseHead(std::string_view data, const ParserLimits& limits, ParsedHead* head,
                     std::string* error) {
    const std::size_t delimiter = data.find("\r\n\r\n");
    if (delimiter == std::string_view::npos) {
        if (data.size() > limits.max_header_bytes) {
            *error = "HTTP header exceeds limit";
            return ParseState::kError;
        }
        return ParseState::kNeedMoreData;
    }
    head->head_bytes = delimiter + 4U;
    if (head->head_bytes > limits.max_header_bytes) {
        *error = "HTTP header exceeds limit";
        return ParseState::kError;
    }

    const std::string_view block = data.substr(0, delimiter);
    const std::size_t first_line_end = block.find("\r\n");
    const std::string_view start_line =
        first_line_end == std::string_view::npos ? block : block.substr(0, first_line_end);
    if (start_line.empty() || start_line.size() > limits.max_start_line_bytes) {
        *error = "HTTP start line is empty or exceeds limit";
        return ParseState::kError;
    }
    head->start_line = std::string(start_line);

    std::size_t position = first_line_end == std::string_view::npos ? block.size()
                                                                    : first_line_end + 2U;
    std::size_t header_count = 0;
    std::optional<std::size_t> content_length;
    while (position < block.size()) {
        const std::size_t line_end = block.find("\r\n", position);
        const std::size_t end = line_end == std::string_view::npos ? block.size() : line_end;
        const std::string_view line = block.substr(position, end - position);
        position = line_end == std::string_view::npos ? block.size() : line_end + 2U;
        if (line.empty()) {
            continue;
        }
        if (++header_count > limits.max_header_count) {
            *error = "HTTP header count exceeds limit";
            return ParseState::kError;
        }
        if (line.front() == ' ' || line.front() == '\t') {
            *error = "Folded HTTP headers are not supported";
            return ParseState::kError;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0U) {
            *error = "HTTP header is missing a colon";
            return ParseState::kError;
        }
        const std::string name = toLowerAscii(trim(line.substr(0, colon)));
        const std::string value = trim(line.substr(colon + 1U));
        if (name.empty()) {
            *error = "HTTP header name must not be empty";
            return ParseState::kError;
        }
        if (head->headers.contains(name)) {
            *error = "Duplicate HTTP header is not allowed: " + name;
            return ParseState::kError;
        }
        head->headers.emplace(name, value);

        if (name == "content-length") {
            std::size_t parsed = 0;
            if (!parseUnsigned(value, &parsed)) {
                *error = "Invalid Content-Length";
                return ParseState::kError;
            }
            content_length = parsed;
        } else if (name == "transfer-encoding") {
            const std::string lower_value = toLowerAscii(value);
            if (lower_value == "chunked") {
                head->chunked = true;
            } else {
                *error = "Only Transfer-Encoding: chunked is supported";
                return ParseState::kError;
            }
        }
    }

    if (content_length.has_value() && head->chunked) {
        *error = "Content-Length and chunked transfer encoding cannot be used together";
        return ParseState::kError;
    }
    head->content_length = content_length.value_or(0U);
    const std::string connection = toLowerAscii(headerValue(head->headers, "connection"));
    head->keep_alive = connection != "close";
    return ParseState::kComplete;
}

ParseState parseChunkedBody(std::string_view data, const ParserLimits& limits, std::string* body,
                            std::size_t* consumed, std::string* error) {
    std::size_t position = 0;
    std::string decoded;
    while (true) {
        const std::size_t size_line_end = data.find("\r\n", position);
        if (size_line_end == std::string_view::npos) {
            return ParseState::kNeedMoreData;
        }
        std::string_view size_token = data.substr(position, size_line_end - position);
        const std::size_t semicolon = size_token.find(';');
        if (semicolon != std::string_view::npos) {
            size_token = size_token.substr(0, semicolon);
        }
        if (size_token.empty()) {
            *error = "Chunk size must not be empty";
            return ParseState::kError;
        }
        std::uint64_t chunk_size = 0;
        const auto [pointer, parse_error] = std::from_chars(
            size_token.data(), size_token.data() + static_cast<std::ptrdiff_t>(size_token.size()),
            chunk_size, 16);
        if (parse_error != std::errc{} ||
            pointer != size_token.data() + static_cast<std::ptrdiff_t>(size_token.size())) {
            *error = "Invalid chunk size";
            return ParseState::kError;
        }
        position = size_line_end + 2U;
        if (chunk_size == 0U) {
            if (data.size() < position + 2U) {
                return ParseState::kNeedMoreData;
            }
            if (data.substr(position, 2U) != "\r\n") {
                *error = "Chunk trailers are not supported";
                return ParseState::kError;
            }
            position += 2U;
            *body = std::move(decoded);
            *consumed = position;
            return ParseState::kComplete;
        }
        if (chunk_size > static_cast<std::uint64_t>(limits.max_body_bytes) ||
            decoded.size() > limits.max_body_bytes - static_cast<std::size_t>(chunk_size)) {
            *error = "Chunked body exceeds limit";
            return ParseState::kError;
        }
        const std::size_t size = static_cast<std::size_t>(chunk_size);
        if (data.size() < position + size + 2U) {
            return ParseState::kNeedMoreData;
        }
        decoded.append(data.substr(position, size));
        position += size;
        if (data.substr(position, 2U) != "\r\n") {
            *error = "Missing CRLF after chunk data";
            return ParseState::kError;
        }
        position += 2U;
    }
}

bool parseRequestLine(const std::string& line, HttpRequest* request, std::string* error) {
    std::istringstream stream(line);
    if (!(stream >> request->method >> request->path >> request->version)) {
        *error = "Malformed HTTP request line";
        return false;
    }
    std::string extra;
    if (stream >> extra) {
        *error = "HTTP request line contains extra fields";
        return false;
    }
    if (request->version != "HTTP/1.1") {
        *error = "Only HTTP/1.1 is supported";
        return false;
    }
    if (request->path.empty() || request->path.front() != '/') {
        *error = "HTTP path must start with /";
        return false;
    }
    return true;
}

bool parseStatusLine(const std::string& line, HttpResponse* response, std::string* error) {
    std::istringstream stream(line);
    if (!(stream >> response->version >> response->status_code)) {
        *error = "Malformed HTTP status line";
        return false;
    }
    std::getline(stream, response->reason);
    response->reason = trim(response->reason);
    if (response->version != "HTTP/1.1") {
        *error = "Only HTTP/1.1 is supported Response";
        return false;
    }
    if (response->status_code < 100 || response->status_code > 599) {
        *error = "HTTP status code is out of range";
        return false;
    }
    return true;
}

}  // namespace

ParseState HttpRequestParser::parse(nebula::net::Buffer* buffer, HttpRequest* request,
                                    std::string* error) const {
    const std::string_view data(buffer->peek(), buffer->readableBytes());
    ParsedHead head;
    const ParseState head_state = parseHead(data, limits_, &head, error);
    if (head_state != ParseState::kComplete) {
        return head_state;
    }
    if (head.chunked) {
        *error = "Chunked client request bodies are not supported";
        return ParseState::kError;
    }
    if (head.content_length > limits_.max_body_bytes) {
        *error = "HTTP request body exceeds limit";
        return ParseState::kError;
    }
    if (data.size() < head.head_bytes + head.content_length) {
        return ParseState::kNeedMoreData;
    }

    HttpRequest parsed;
    if (!parseRequestLine(head.start_line, &parsed, error)) {
        return ParseState::kError;
    }
    parsed.headers = std::move(head.headers);
    parsed.keep_alive = head.keep_alive;
    parsed.body = std::string(data.substr(head.head_bytes, head.content_length));
    buffer->retrieve(head.head_bytes + head.content_length);
    *request = std::move(parsed);
    return ParseState::kComplete;
}

ParseState HttpResponseParser::parse(nebula::net::Buffer* buffer, HttpResponse* response,
                                     std::string* error) const {
    const std::string_view data(buffer->peek(), buffer->readableBytes());
    ParsedHead head;
    const ParseState head_state = parseHead(data, limits_, &head, error);
    if (head_state != ParseState::kComplete) {
        return head_state;
    }

    HttpResponse parsed;
    if (!parseStatusLine(head.start_line, &parsed, error)) {
        return ParseState::kError;
    }
    parsed.headers = std::move(head.headers);
    parsed.keep_alive = head.keep_alive;

    if (head.chunked) {
        std::size_t body_bytes = 0;
        const ParseState body_state = parseChunkedBody(data.substr(head.head_bytes), limits_,
                                                       &parsed.body, &body_bytes, error);
        if (body_state != ParseState::kComplete) {
            return body_state;
        }
        buffer->retrieve(head.head_bytes + body_bytes);
    } else {
        if (head.content_length > limits_.max_body_bytes) {
            *error = "HTTP response body exceeds limit";
            return ParseState::kError;
        }
        if (data.size() < head.head_bytes + head.content_length) {
            return ParseState::kNeedMoreData;
        }
        parsed.body = std::string(data.substr(head.head_bytes, head.content_length));
        buffer->retrieve(head.head_bytes + head.content_length);
    }

    *response = std::move(parsed);
    return ParseState::kComplete;
}

}  // namespace infergate::http
