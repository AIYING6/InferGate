#include "infergate/http/http_stream_parser.h"

#include <charconv>
#include <cstdint>
#include <limits>
#include <sstream>
#include <string_view>

#include "nebula/net/buffer.h"

namespace infergate::http {
namespace {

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
    const auto [pointer, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || pointer != text.data() + text.size() ||
        parsed > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
        return false;
    }
    *value = static_cast<std::size_t>(parsed);
    return true;
}

bool parseStatusLine(std::string_view line, HttpResponse* response, std::string* error) {
    std::istringstream stream{std::string(line)};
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

HttpStreamParseState HttpStreamingResponseParser::parse(
    nebula::net::Buffer* buffer, HttpStreamParseOutput* output, std::string* error) {
    if (buffer == nullptr || output == nullptr || error == nullptr) {
        return HttpStreamParseState::kError;
    }
    *output = {};
    error->clear();
    if (phase_ == Phase::kError) {
        *error = "Streaming HTTP parser is in an error state; reset it first";
        return HttpStreamParseState::kError;
    }
    if (phase_ == Phase::kComplete) {
        output->complete = true;
        return HttpStreamParseState::kComplete;
    }

    bool progressed = false;
    while (true) {
        const std::size_t before = buffer->readableBytes();
        switch (phase_) {
            case Phase::kHead:
                if (!parseHead(buffer, output, error)) {
                    if (phase_ == Phase::kError) {
                        return HttpStreamParseState::kError;
                    }
                    return progressed ? HttpStreamParseState::kProgress
                                      : HttpStreamParseState::kNeedMoreData;
                }
                progressed = true;
                break;
            case Phase::kContentLengthBody:
                if (!parseContentLengthBody(buffer, output)) {
                    return progressed ? HttpStreamParseState::kProgress
                                      : HttpStreamParseState::kNeedMoreData;
                }
                progressed = true;
                break;
            case Phase::kChunkSize:
            case Phase::kChunkData:
            case Phase::kChunkDataCrlf:
            case Phase::kFinalCrlf:
                if (!parseChunkedBody(buffer, output, error)) {
                    if (phase_ == Phase::kError) {
                        return HttpStreamParseState::kError;
                    }
                    return progressed ? HttpStreamParseState::kProgress
                                      : HttpStreamParseState::kNeedMoreData;
                }
                progressed = true;
                break;
            case Phase::kComplete:
                output->complete = true;
                return HttpStreamParseState::kComplete;
            case Phase::kError:
                return HttpStreamParseState::kError;
        }
        if (phase_ == Phase::kComplete) {
            output->complete = true;
            return HttpStreamParseState::kComplete;
        }
        if (buffer->readableBytes() == before) {
            break;
        }
    }
    return progressed ? HttpStreamParseState::kProgress : HttpStreamParseState::kNeedMoreData;
}

void HttpStreamingResponseParser::reset() {
    phase_ = Phase::kHead;
    remaining_content_length_ = 0U;
    remaining_chunk_bytes_ = 0U;
    total_body_bytes_ = 0U;
}

bool HttpStreamingResponseParser::parseHead(nebula::net::Buffer* buffer,
                                            HttpStreamParseOutput* output,
                                            std::string* error) {
    const std::string_view data(buffer->peek(), buffer->readableBytes());
    const std::size_t delimiter = data.find("\r\n\r\n");
    if (delimiter == std::string_view::npos) {
        if (data.size() > limits_.max_header_bytes) {
            fail("HTTP header exceeds limit", error);
        }
        return false;
    }
    const std::size_t head_bytes = delimiter + 4U;
    if (head_bytes > limits_.max_header_bytes) {
        fail("HTTP header exceeds limit", error);
        return false;
    }

    const std::string_view block = data.substr(0, delimiter);
    const std::size_t first_line_end = block.find("\r\n");
    const std::string_view start_line = first_line_end == std::string_view::npos
                                            ? block
                                            : block.substr(0, first_line_end);
    if (start_line.empty() || start_line.size() > limits_.max_start_line_bytes) {
        fail("HTTP start line is empty or exceeds limit", error);
        return false;
    }

    HttpResponse response;
    if (!parseStatusLine(start_line, &response, error)) {
        phase_ = Phase::kError;
        return false;
    }

    std::size_t position = first_line_end == std::string_view::npos ? block.size()
                                                                    : first_line_end + 2U;
    std::size_t header_count = 0U;
    std::optional<std::size_t> content_length;
    bool chunked = false;
    while (position < block.size()) {
        const std::size_t line_end = block.find("\r\n", position);
        const std::size_t end = line_end == std::string_view::npos ? block.size() : line_end;
        const std::string_view line = block.substr(position, end - position);
        position = line_end == std::string_view::npos ? block.size() : line_end + 2U;
        if (line.empty()) {
            continue;
        }
        if (++header_count > limits_.max_header_count) {
            fail("HTTP header count exceeds limit", error);
            return false;
        }
        if (line.front() == ' ' || line.front() == '\t') {
            fail("Folded HTTP headers are not supported", error);
            return false;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0U) {
            fail("HTTP header is missing a colon", error);
            return false;
        }
        const std::string name = toLowerAscii(trim(line.substr(0, colon)));
        const std::string value = trim(line.substr(colon + 1U));
        if (name.empty() || response.headers.contains(name)) {
            fail("HTTP header name is empty or duplicated: " + name, error);
            return false;
        }
        response.headers.emplace(name, value);
        if (name == "content-length") {
            std::size_t parsed = 0U;
            if (!parseUnsigned(value, &parsed)) {
                fail("Invalid Content-Length", error);
                return false;
            }
            content_length = parsed;
        } else if (name == "transfer-encoding") {
            if (toLowerAscii(value) != "chunked") {
                fail("Only Transfer-Encoding: chunked is supported", error);
                return false;
            }
            chunked = true;
        }
    }

    if (chunked && content_length.has_value()) {
        fail("Content-Length and chunked transfer encoding cannot be used together", error);
        return false;
    }
    const std::string connection = toLowerAscii(headerValue(response.headers, "connection"));
    response.keep_alive = connection != "close";
    buffer->retrieve(head_bytes);
    output->headers = response;

    if (chunked) {
        phase_ = Phase::kChunkSize;
    } else {
        remaining_content_length_ = content_length.value_or(0U);
        if (remaining_content_length_ > limits_.max_body_bytes) {
            fail("HTTP response body exceeds limit", error);
            return false;
        }
        phase_ = remaining_content_length_ == 0U ? Phase::kComplete
                                                 : Phase::kContentLengthBody;
    }
    return true;
}

bool HttpStreamingResponseParser::parseContentLengthBody(
    nebula::net::Buffer* buffer, HttpStreamParseOutput* output) {
    if (remaining_content_length_ == 0U) {
        phase_ = Phase::kComplete;
        return true;
    }
    if (buffer->readableBytes() == 0U) {
        return false;
    }
    const std::size_t amount =
        std::min(buffer->readableBytes(), remaining_content_length_);
    output->body_chunks.push_back(buffer->retrieveAsString(amount));
    remaining_content_length_ -= amount;
    total_body_bytes_ += amount;
    if (remaining_content_length_ == 0U) {
        phase_ = Phase::kComplete;
    }
    return true;
}

bool HttpStreamingResponseParser::parseChunkedBody(
    nebula::net::Buffer* buffer, HttpStreamParseOutput* output, std::string* error) {
    if (phase_ == Phase::kChunkSize) {
        const std::string_view data(buffer->peek(), buffer->readableBytes());
        const std::size_t line_end = data.find("\r\n");
        if (line_end == std::string_view::npos) {
            if (data.size() > limits_.max_start_line_bytes) {
                fail("Chunk-size line exceeds limit", error);
            }
            return false;
        }
        std::string_view token = data.substr(0, line_end);
        const std::size_t semicolon = token.find(';');
        if (semicolon != std::string_view::npos) {
            token = token.substr(0, semicolon);
        }
        if (token.empty()) {
            fail("Chunk size must not be empty", error);
            return false;
        }
        std::uint64_t parsed = 0U;
        const auto [pointer, parse_error] = std::from_chars(
            token.data(), token.data() + token.size(), parsed, 16);
        if (parse_error != std::errc{} || pointer != token.data() + token.size() ||
            parsed > static_cast<std::uint64_t>(limits_.max_body_bytes)) {
            fail("Invalid chunk size or chunk size exceeds limit", error);
            return false;
        }
        buffer->retrieve(line_end + 2U);
        remaining_chunk_bytes_ = static_cast<std::size_t>(parsed);
        phase_ = remaining_chunk_bytes_ == 0U ? Phase::kFinalCrlf : Phase::kChunkData;
        return true;
    }

    if (phase_ == Phase::kChunkData) {
        if (buffer->readableBytes() == 0U) {
            return false;
        }
        const std::size_t amount =
            std::min(buffer->readableBytes(), remaining_chunk_bytes_);
        if (amount > limits_.max_body_bytes ||
            total_body_bytes_ > limits_.max_body_bytes - amount) {
            fail("Chunked body exceeds limit", error);
            return false;
        }
        output->body_chunks.push_back(buffer->retrieveAsString(amount));
        remaining_chunk_bytes_ -= amount;
        total_body_bytes_ += amount;
        if (remaining_chunk_bytes_ == 0U) {
            phase_ = Phase::kChunkDataCrlf;
        }
        return true;
    }

    if (phase_ == Phase::kChunkDataCrlf) {
        if (buffer->readableBytes() < 2U) {
            return false;
        }
        const std::string_view marker(buffer->peek(), 2U);
        if (marker != "\r\n") {
            fail("Missing CRLF after chunk data", error);
            return false;
        }
        buffer->retrieve(2U);
        phase_ = Phase::kChunkSize;
        return true;
    }

    if (phase_ == Phase::kFinalCrlf) {
        if (buffer->readableBytes() < 2U) {
            return false;
        }
        const std::string_view marker(buffer->peek(), 2U);
        if (marker != "\r\n") {
            fail("Chunk trailers are not supported", error);
            return false;
        }
        buffer->retrieve(2U);
        phase_ = Phase::kComplete;
        return true;
    }
    return false;
}

void HttpStreamingResponseParser::fail(std::string message, std::string* error) {
    phase_ = Phase::kError;
    *error = std::move(message);
}

}  // namespace infergate::http
