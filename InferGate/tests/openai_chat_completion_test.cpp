#include <algorithm>
#include <cstdlib>
#include <string>

#include "infergate/json/value.h"
#include "infergate/openai/chat_completion.h"
#include "test_support.h"

int main() {
    const std::string valid = R"({
        "model":"demo-model",
        "messages":[{"role":"user","content":"你好"}],
        "stream":false,
        "max_tokens":128,
        "temperature":0.7,
        "top_p":0.9,
        "stop":["END"],
        "user":"tenant-a"
    })";
    auto request = infergate::openai::parseChatCompletionRequest(valid);
    INFERGATE_CHECK(request.ok());
    INFERGATE_CHECK(request.value().model == "demo-model");
    INFERGATE_CHECK(infergate::openai::lastUserContent(request.value()) == "你好");
    INFERGATE_CHECK(infergate::openai::estimateInputTokens(request.value()) > 0U);
    INFERGATE_CHECK(infergate::openai::prefixCacheKey(request.value()).empty());

    auto prefixed = infergate::openai::parseChatCompletionRequest(
        R"({"model":"m","messages":[{"role":"system","content":"fixed system prompt"},{"role":"user","content":"x"}]})");
    INFERGATE_CHECK(prefixed.ok());
    const std::string prefix_key = infergate::openai::prefixCacheKey(prefixed.value());
    INFERGATE_CHECK(!prefix_key.empty());
    INFERGATE_CHECK(prefix_key == infergate::openai::prefixCacheKey(prefixed.value()));

    // ---- prefixCacheBlocks: hash-chain over all messages -----------------
    // Empty prompt -> no blocks.
    INFERGATE_CHECK(infergate::openai::prefixCacheBlocks(
                               infergate::openai::ChatCompletionRequest{})
                        .empty());
    // Deterministic.
    const auto blocks_a = infergate::openai::prefixCacheBlocks(prefixed.value());
    INFERGATE_CHECK(!blocks_a.empty());
    INFERGATE_CHECK(blocks_a == infergate::openai::prefixCacheBlocks(prefixed.value()));
    // A short prompt is one block; a prompt over 64 rendered bytes is more.
    auto short_request = infergate::openai::parseChatCompletionRequest(
        R"({"model":"m","messages":[{"role":"user","content":"hi"}]})");
    INFERGATE_CHECK(short_request.ok());
    INFERGATE_CHECK(infergate::openai::prefixCacheBlocks(short_request.value()).size() == 1U);
    // Multi-turn: turn N+1 appends a message. Every block of turn N must be
    // reproduced verbatim as a prefix of turn N+1's chain, so affinity == 1.0
    // when the backend served turn N.
    std::string turn1_json =
        R"({"model":"m","messages":[{"role":"system","content":")" + std::string(100U, 'S') +
        R"("},{"role":"user","content":"first question"}]})";
    auto turn1 = infergate::openai::parseChatCompletionRequest(turn1_json);
    INFERGATE_CHECK(turn1.ok());
    // "system\0" + 100 S + "\0" + "user\0" + "first question\0" = 128 bytes -> 2 blocks.
    const auto turn1_blocks = infergate::openai::prefixCacheBlocks(turn1.value());
    INFERGATE_CHECK(turn1_blocks.size() == 2U);
    infergate::openai::ChatCompletionRequest turn2 = turn1.value();
    turn2.messages.push_back({"assistant", "first answer"});
    turn2.messages.push_back({"user", "second question"});
    const auto turn2_blocks = infergate::openai::prefixCacheBlocks(turn2);
    INFERGATE_CHECK(turn2_blocks.size() > turn1_blocks.size());
    INFERGATE_CHECK(std::equal(turn1_blocks.begin(), turn1_blocks.end(), turn2_blocks.begin()));
    // Changing one byte in the system prompt changes every block after it.
    infergate::openai::ChatCompletionRequest mutated = turn1.value();
    mutated.messages[0].content[50] = 'T';
    const auto mutated_blocks = infergate::openai::prefixCacheBlocks(mutated);
    INFERGATE_CHECK(mutated_blocks.size() == turn1_blocks.size());
    INFERGATE_CHECK(mutated_blocks != turn1_blocks);
    INFERGATE_CHECK(mutated_blocks[turn1_blocks.size() / 2U] != turn1_blocks[turn1_blocks.size() / 2U]);
    // Role boundary is hashed: "ab"+"c" (user) != "a"+"bc" (user).
    auto split_a = infergate::openai::parseChatCompletionRequest(
        R"({"model":"m","messages":[{"role":"user","content":"ab"},{"role":"user","content":"c"}]})");
    auto split_b = infergate::openai::parseChatCompletionRequest(
        R"({"model":"m","messages":[{"role":"user","content":"a"},{"role":"user","content":"bc"}]})");
    INFERGATE_CHECK(split_a.ok() && split_b.ok());
    INFERGATE_CHECK(infergate::openai::prefixCacheBlocks(split_a.value()) !=
                    infergate::openai::prefixCacheBlocks(split_b.value()));

    auto empty_tools = infergate::openai::parseChatCompletionRequest(
        R"({"model":"m","messages":[{"role":"user","content":"x"}],"tools":[]})");
    INFERGATE_CHECK(empty_tools.ok());
    INFERGATE_CHECK(!empty_tools.value().requires_tools);

    auto tool_request = infergate::openai::parseChatCompletionRequest(
        R"({"model":"m","messages":[{"role":"user","content":"weather"}],"tools":[{"type":"function","function":{"name":"weather","parameters":{"type":"object"}}}],"tool_choice":"auto"})");
    INFERGATE_CHECK(tool_request.ok());
    INFERGATE_CHECK(tool_request.value().requires_tools);

    auto tool_followup = infergate::openai::parseChatCompletionRequest(
        R"({"model":"m","messages":[{"role":"assistant","tool_calls":[{"id":"call-1","type":"function","function":{"name":"weather","arguments":"{}"}}]},{"role":"tool","content":"sunny","tool_call_id":"call-1"}],"tools":[{"type":"function","function":{"name":"weather"}}]})");
    INFERGATE_CHECK(tool_followup.ok());
    INFERGATE_CHECK(tool_followup.value().requires_tools);

    auto missing_tool_call_id = infergate::openai::parseChatCompletionRequest(
        R"({"model":"m","messages":[{"role":"tool","content":"sunny"}]})");
    INFERGATE_CHECK(!missing_tool_call_id.ok());

    auto invalid_range = infergate::openai::parseChatCompletionRequest(
        R"({"model":"m","messages":[{"role":"user","content":"x"}],"temperature":9})");
    INFERGATE_CHECK(!invalid_range.ok());

    const std::string response = infergate::openai::makeChatCompletionResponse(
        request.value(), "回答", "req_1", 123);
    auto parsed_response = infergate::json::parse(response);
    INFERGATE_CHECK(parsed_response.ok());
    INFERGATE_CHECK(parsed_response.value().find("choices") != nullptr);

    const std::string error = infergate::openai::makeErrorResponse(
        "错误", "invalid_request_error", "bad_request", "req_2");
    auto parsed_error = infergate::json::parse(error);
    INFERGATE_CHECK(parsed_error.ok());
    INFERGATE_CHECK(parsed_error.value().find("error") != nullptr);
    return EXIT_SUCCESS;
}
