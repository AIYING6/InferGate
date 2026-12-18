#include <cstdlib>
#include <string>
#include <vector>

#include "infergate/http/sse.h"
#include "test_support.h"

int main() {
    infergate::http::SseParser parser;
    std::vector<infergate::http::SseEvent> events;
    std::string error;

    const std::string stream =
        ": comment\n"
        "event: token\n"
        "id: 7\n"
        "data: first line\n"
        "data: second line\n"
        "retry: 1500\n\n"
        "data: [DONE]\n\n";

    for (const char byte : stream) {
        const auto state = parser.feed(std::string_view(&byte, 1U), &events, &error);
        INFERGATE_CHECK(state != infergate::http::SseParseState::kError);
        if (!events.empty()) {
            if (events.front().data == "[DONE]") {
                INFERGATE_CHECK(events.size() == 1U);
                INFERGATE_CHECK(events.front().event.empty());
            } else {
                INFERGATE_CHECK(events.size() == 1U);
                INFERGATE_CHECK(events.front().event == "token");
                INFERGATE_CHECK(events.front().id == "7");
                INFERGATE_CHECK(events.front().data == "first line\nsecond line");
                INFERGATE_CHECK(events.front().retry_ms == 1500U);
            }
        }
    }
    INFERGATE_CHECK(parser.bufferedBytes() == 0U);

    infergate::http::SseEvent event;
    event.data = "a\nb";
    const std::string encoded = infergate::http::serializeSseEvent(event);
    INFERGATE_CHECK(encoded == "data: a\ndata: b\n\n");

    infergate::http::SseLimits limits;
    limits.max_buffer_bytes = 8U;
    limits.max_line_bytes = 4U;
    infergate::http::SseParser limited(limits);
    const auto bad = limited.feed("12345", &events, &error);
    INFERGATE_CHECK(bad == infergate::http::SseParseState::kError);
    INFERGATE_CHECK(!error.empty());
    return EXIT_SUCCESS;
}
