#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "nebula/base/result.h"

namespace infergate::openai {

struct ChatMessage {
    std::string role;
    std::string content;
};

struct ChatCompletionRequest {
    std::string model;
    std::vector<ChatMessage> messages;
    bool stream{false};
    std::optional<int> max_tokens;
    std::optional<double> temperature;
    std::optional<double> top_p;
    std::vector<std::string> stop;
    std::optional<std::string> user;
    bool include_usage{false};
    // True when the request carries tools and tool execution is not explicitly disabled.
    bool requires_tools{false};
};

nebula::base::Result<ChatCompletionRequest> parseChatCompletionRequest(
    const std::string& body);

std::string makeChatCompletionResponse(const ChatCompletionRequest& request,
                                       std::string content, std::string request_id,
                                       std::int64_t created_at);
std::string makeChatCompletionChunk(const ChatCompletionRequest& request,
                                    std::string content, std::string request_id,
                                    std::int64_t created_at, bool include_role,
                                    std::optional<std::string> finish_reason = std::nullopt);
std::string makeChatCompletionUsageChunk(const ChatCompletionRequest& request,
                                         std::string request_id,
                                         std::int64_t created_at,
                                         std::int64_t completion_tokens);
std::string makeErrorResponse(std::string message, std::string type, std::string code,
                              std::string request_id);
std::string lastUserContent(const ChatCompletionRequest& request);
std::size_t estimateInputTokens(const ChatCompletionRequest& request);
std::string prefixCacheKey(const ChatCompletionRequest& request);
// Block-hash chain over the rendered prompt (all messages, in order). Block i
// hashes block i-1's hash plus its own bytes, so a change anywhere invalidates
// every later block. Each block covers up to 64 rendered bytes; a prompt with
// N blocks yields N hashes, the last covering a partial block if any.
std::vector<std::uint64_t> prefixCacheBlocks(const ChatCompletionRequest& request);

}  // namespace infergate::openai
