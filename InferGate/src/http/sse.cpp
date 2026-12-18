#include "infergate/http/sse.h"

#include <charconv>
#include <limits>
#include <sstream>

namespace infergate::http {
namespace {

std::string_view removeOptionalSpace(std::string_view value) {
    if (!value.empty() && value.front() == ' ') {
        value.remove_prefix(1U);
    }
    return value;
}

bool parseRetry(std::string_view value, unsigned long long* output) {
    if (value.empty()) {
        return false;
    }
    unsigned long long parsed = 0;
    const auto [end, error] =
        std::from_chars(value.data(), value.data() + value.size(), parsed, 10);
    if (error != std::errc{} || end != value.data() + value.size()) {
        return false;
    }
    *output = parsed;
    return true;
}

void appendField(std::ostringstream& stream, std::string_view name,
                 std::string_view value) {
    std::size_t begin = 0;
    while (begin <= value.size()) {
        const std::size_t newline = value.find('\n', begin);
        const std::size_t end = newline == std::string_view::npos ? value.size() : newline;
        stream << name << ": " << value.substr(begin, end - begin) << "\n";
        if (newline == std::string_view::npos) {
            break;
        }
        begin = newline + 1U;
    }
}

}  // namespace

SseParseState SseParser::feed(std::string_view bytes, std::vector<SseEvent>* events,
                              std::string* error) {
    if (events == nullptr || error == nullptr) {
        return SseParseState::kError;
    }
    events->clear();
    error->clear();

    if (bytes.size() > limits_.max_buffer_bytes ||
        buffer_.size() > limits_.max_buffer_bytes - bytes.size()) {
        *error = "SSE input buffer exceeds limit";
        return SseParseState::kError;
    }
    buffer_.append(bytes);

    bool progressed = false;
    while (true) {
        const std::size_t newline = buffer_.find('\n');
        if (newline == std::string::npos) {
            if (buffer_.size() > limits_.max_line_bytes) {
                *error = "SSE line exceeds limit";
                return SseParseState::kError;
            }
            break;
        }

        std::string line = buffer_.substr(0, newline);
        buffer_.erase(0, newline + 1U);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.size() > limits_.max_line_bytes) {
            *error = "SSE line exceeds limit";
            return SseParseState::kError;
        }
        if (!consumeLine(line, events, error)) {
            return SseParseState::kError;
        }
        progressed = true;
    }

    if (!events->empty() || progressed) {
        return SseParseState::kProgress;
    }
    return SseParseState::kNeedMoreData;
}

void SseParser::reset() {
    buffer_.clear();
    current_ = {};
    current_event_bytes_ = 0U;
    has_field_ = false;
}

bool SseParser::consumeLine(std::string_view line, std::vector<SseEvent>* events,
                            std::string* error) {
    if (line.empty()) {
        return dispatchEvent(events, error);
    }
    if (line.front() == ':') {
        return true;
    }

    const std::size_t colon = line.find(':');
    const std::string_view field =
        colon == std::string_view::npos ? line : line.substr(0, colon);
    const std::string_view value = colon == std::string_view::npos
                                       ? std::string_view{}
                                       : removeOptionalSpace(line.substr(colon + 1U));

    if (field == "data") {
        const std::size_t extra = value.size() + (current_.data.empty() ? 0U : 1U);
        if (extra > limits_.max_event_bytes ||
            current_event_bytes_ > limits_.max_event_bytes - extra) {
            *error = "SSE event exceeds limit";
            return false;
        }
        if (!current_.data.empty()) {
            current_.data.push_back('\n');
        }
        current_.data.append(value);
        current_event_bytes_ += extra;
        has_field_ = true;
        return true;
    }
    if (field == "event") {
        if (value.size() > limits_.max_event_bytes) {
            *error = "SSE event field exceeds limit";
            return false;
        }
        current_.event.assign(value);
        has_field_ = true;
        return true;
    }
    if (field == "id") {
        if (value.find('\0') != std::string_view::npos) {
            return true;
        }
        if (value.size() > limits_.max_event_bytes) {
            *error = "SSE id field exceeds limit";
            return false;
        }
        current_.id.assign(value);
        has_field_ = true;
        return true;
    }
    if (field == "retry") {
        unsigned long long retry = 0;
        if (parseRetry(value, &retry)) {
            current_.retry_ms = retry;
            has_field_ = true;
        }
        return true;
    }

    // SSE 规范允许忽略未知字段，便于未来扩展。
    return true;
}

bool SseParser::dispatchEvent(std::vector<SseEvent>* events, std::string* error) {
    (void)error;
    if (has_field_ && !current_.data.empty()) {
        events->push_back(std::move(current_));
    }
    current_ = {};
    current_event_bytes_ = 0U;
    has_field_ = false;
    return true;
}

std::string serializeSseEvent(const SseEvent& event) {
    std::ostringstream stream;
    if (!event.event.empty()) {
        appendField(stream, "event", event.event);
    }
    if (!event.id.empty()) {
        appendField(stream, "id", event.id);
    }
    if (event.retry_ms.has_value()) {
        stream << "retry: " << *event.retry_ms << "\n";
    }
    appendField(stream, "data", event.data);
    stream << '\n';
    return stream.str();
}

std::string serializeSseData(std::string_view data) {
    SseEvent event;
    event.data = std::string(data);
    return serializeSseEvent(event);
}

}  // namespace infergate::http
