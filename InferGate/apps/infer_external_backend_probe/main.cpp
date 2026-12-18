#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>

#include "infergate/backend/http_backend_client.h"
#include "infergate/json/value.h"

namespace {

std::uint16_t parsePort(const char* text) {
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (end == text || *end != '\0' || value <= 0 || value > 65535) {
        throw std::invalid_argument("port must be in 1..65535");
    }
    return static_cast<std::uint16_t>(value);
}

std::string makeBody(const std::string& model, bool stream) {
    infergate::json::Value::Object message;
    message.emplace("role", "user");
    message.emplace("content", "Reply with the word pong.");

    infergate::json::Value::Array messages;
    messages.emplace_back(std::move(message));

    infergate::json::Value::Object root;
    root.emplace("model", model);
    root.emplace("messages", std::move(messages));
    root.emplace("stream", stream);
    root.emplace("max_tokens", static_cast<std::int64_t>(16));
    return infergate::json::stringify(infergate::json::Value(std::move(root)));
}

bool validateBufferedResponse(const infergate::http::HttpResponse& response,
                              std::string* detail) {
    if (response.status_code != 200) {
        *detail = "non-stream status=" + std::to_string(response.status_code) +
                  " body=" + response.body;
        return false;
    }
    auto parsed = infergate::json::parse(response.body);
    if (!parsed.ok() || !parsed.value().isObject()) {
        *detail = "non-stream body is not a JSON object";
        return false;
    }
    const auto* choices = parsed.value().find("choices");
    if (choices == nullptr || !choices->isArray() || choices->asArray().empty()) {
        *detail = "non-stream response lacks non-empty choices[]";
        return false;
    }
    *detail = "status=200 choices=" + std::to_string(choices->asArray().size());
    return true;
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        const std::string host = argc > 1 ? argv[1] : "127.0.0.1";
        const std::uint16_t port = argc > 2 ? parsePort(argv[2]) : 9001U;
        const std::string model = argc > 3 ? argv[3] : "demo-model";
        const bool check_stream = argc <= 4 || std::string(argv[4]) != "no-stream";

        auto client = infergate::backend::HttpBackendClient::create(host, port, 8U);
        client->start();

        auto buffered_promise = std::make_shared<std::promise<nebula::base::Result<infergate::http::HttpResponse>>>();
        auto buffered_future = buffered_promise->get_future();
        client->post("/v1/chat/completions", makeBody(model, false), {},
                     [buffered_promise](auto result) mutable {
                         buffered_promise->set_value(std::move(result));
                     });

        if (buffered_future.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
            client->stop();
            std::cerr << "BACKEND_CONTRACT_FAIL non-stream timeout\n";
            return EXIT_FAILURE;
        }
        auto buffered_result = buffered_future.get();
        if (!buffered_result.ok()) {
            client->stop();
            std::cerr << "BACKEND_CONTRACT_FAIL non-stream transport="
                      << buffered_result.status().message() << '\n';
            return EXIT_FAILURE;
        }
        std::string buffered_detail;
        if (!validateBufferedResponse(buffered_result.value(), &buffered_detail)) {
            client->stop();
            std::cerr << "BACKEND_CONTRACT_FAIL " << buffered_detail << '\n';
            return EXIT_FAILURE;
        }

        std::string stream_detail = "skipped";
        if (check_stream) {
            struct StreamState {
                int status{0};
                std::string body;
                std::promise<nebula::base::Status> completion;
            };
            auto state = std::make_shared<StreamState>();
            auto stream_future = state->completion.get_future();
            infergate::backend::HttpBackendClient::StreamCallbacks callbacks;
            callbacks.on_headers = [state](infergate::http::HttpResponse response) {
                state->status = response.status_code;
            };
            callbacks.on_body = [state](std::string chunk) { state->body += chunk; };
            callbacks.on_complete = [state](nebula::base::Status status) mutable {
                state->completion.set_value(std::move(status));
            };
            client->postStream("/v1/chat/completions", makeBody(model, true), {},
                               std::move(callbacks));
            if (stream_future.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
                client->stop();
                std::cerr << "BACKEND_CONTRACT_FAIL streaming timeout\n";
                return EXIT_FAILURE;
            }
            const auto stream_status = stream_future.get();
            if (!stream_status.ok()) {
                client->stop();
                std::cerr << "BACKEND_CONTRACT_FAIL streaming transport="
                          << stream_status.message() << '\n';
                return EXIT_FAILURE;
            }
            if (state->status != 200) {
                client->stop();
                std::cerr << "BACKEND_CONTRACT_FAIL streaming status=" << state->status << '\n';
                return EXIT_FAILURE;
            }
            if (state->body.find("data:") == std::string::npos ||
                state->body.find("[DONE]") == std::string::npos) {
                client->stop();
                std::cerr << "BACKEND_CONTRACT_FAIL streaming body lacks SSE data/[DONE]\n";
                return EXIT_FAILURE;
            }
            stream_detail = "status=200 sse_done=true";
        }

        client->stop();
        std::cout << "OPENAI_BACKEND_CONTRACT_OK\n"
                  << "host=" << host << '\n'
                  << "port=" << port << '\n'
                  << "model=" << model << '\n'
                  << "non_stream=" << buffered_detail << '\n'
                  << "stream=" << stream_detail << '\n';
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << "BACKEND_CONTRACT_FAIL exception=" << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
