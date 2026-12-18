#include <chrono>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>

#include "infergate/backend/mock_backend_server.h"
#include "nebula/net/event_loop.h"

namespace {

int parseInt(const char* text, const char* name, int minimum, int maximum) {
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (end == text || *end != '\0' || value < minimum || value > maximum) {
        throw std::invalid_argument(std::string(name) + " is out of range or malformed");
    }
    return static_cast<int>(value);
}

}  // namespace

int main(int argc, char* argv[]) {
    std::cout.setf(std::ios::unitbuf);
    std::cerr.setf(std::ios::unitbuf);
    try {
        const int port_value = argc > 1 ? parseInt(argv[1], "Backend port", 1, 65535) : 9001;
        const int delay_ms = argc > 2 ? parseInt(argv[2], "response delay", 0, 600000) : 0;
        const int forced_status = argc > 3 ? parseInt(argv[3], "forced status code", 100, 599) : 200;
        const int first_token_ms = argc > 4 ? parseInt(argv[4], "first-token delay", 0, 600000) : 60;
        const int token_interval_ms = argc > 5 ? parseInt(argv[5], "Token interval", 0, 600000) : 30;
        const int event_count = argc > 6 ? parseInt(argv[6], "stream event count", 1, 10000) : 3;
        const int payload_bytes = argc > 7 ? parseInt(argv[7], "payload bytes per event", 0, 131072) : 0;
        const int fail_after = argc > 8 ? parseInt(argv[8], "fail after event count", 0, 10000) : 0;
        const std::string backend_name = argc > 9 ? argv[9] : "mock-backend";
        if (backend_name.empty()) {
            throw std::invalid_argument("Backend name must not be empty");
        }

        infergate::backend::MockBackendOptions options;
        options.response_delay = std::chrono::milliseconds(delay_ms);
        options.forced_status_code = forced_status;
        options.first_token_delay = std::chrono::milliseconds(first_token_ms);
        options.token_interval = std::chrono::milliseconds(token_interval_ms);
        options.stream_event_count = static_cast<std::size_t>(event_count);
        options.stream_payload_bytes = static_cast<std::size_t>(payload_bytes);
        options.fail_after_events = static_cast<std::size_t>(fail_after);
        options.backend_name = backend_name;

        nebula::net::EventLoop loop;
        infergate::backend::MockBackendServer backend(
            &loop, static_cast<std::uint16_t>(port_value), options);
        backend.start();
        std::cout << "InferGate Mock Backend listening on 0.0.0.0:" << port_value
                  << ", delay_ms=" << delay_ms
                  << ", forced_status=" << forced_status
                  << ", first_token_ms=" << first_token_ms
                  << ", token_interval_ms=" << token_interval_ms
                  << ", stream_events=" << event_count
                  << ", payload_bytes=" << payload_bytes
                  << ", fail_after=" << fail_after
                  << "，backend_name=" << backend_name << '\n';
        loop.loop();
    } catch (const std::exception& error) {
        std::cerr << "infer-mock-backend failed to start: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
