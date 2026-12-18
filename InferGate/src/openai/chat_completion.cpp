#include "infergate/openai/chat_completion.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <set>
#include <string_view>
#include <utility>

#include "infergate/json/value.h"
#include "nebula/base/status.h"

namespace infergate::openai {
namespace {

using infergate::json::Value;
using nebula::base::Result;
using nebula::base::Status;
using nebula::base::StatusCode;

Status invalid(std::string message) {
    return Status(StatusCode::kInvalidArgument, std::move(message));
}

const Value* requireField(const Value::Object& object, std::string_view name,
                          std::string* error) {
    const auto iterator = object.find(name);
    if (iterator == object.end()) {
        *error = "Missing required field '" + std::string(name) + "'";
        return nullptr;
    }
    return &iterator->second;
}

bool isInteger(double value) {
    return std::isfinite(value) && std::floor(value) == value;
}

}  // namespace

Result<ChatCompletionRequest> parseChatCompletionRequest(const std::string& body) {
    auto parsed = json::parse(body);
    if (!parsed.ok()) {
        return parsed.status();
    }
    if (!parsed.value().isObject()) {
        return invalid("Request body root must be a JSON object");
    }

    const auto& object = parsed.value().asObject();
    static const std::set<std::string, std::less<>> kSupportedFields = {
        "model",       "messages",    "stream", "max_tokens", "temperature",
        "top_p",       "stop",        "user",   "stream_options", "tools",
        "tool_choice",
    };
    static const std::set<std::string, std::less<>> kKnownUnsupportedFields = {
        "logprobs", "response_format", "audio", "reasoning",
    };

    for (const auto& [name, value] : object) {
        (void)value;
        if (kKnownUnsupportedFields.contains(name)) {
            return invalid("Unsupported field '" + name + "'");
        }
        if (!kSupportedFields.contains(name)) {
            return invalid("Request contains unknown field '" + name + "'");
        }
    }

    ChatCompletionRequest request;
    std::string error;
    const Value* model = requireField(object, "model", &error);
    const Value* messages = requireField(object, "messages", &error);
    if (model == nullptr || messages == nullptr) {
        return invalid(error);
    }
    if (!model->isString() || model->asString().empty()) {
        return invalid("model must be a non-empty string");
    }
    request.model = model->asString();

    if (!messages->isArray() || messages->asArray().empty()) {
        return invalid("messages must be a non-empty array");
    }
    for (std::size_t index = 0; index < messages->asArray().size(); ++index) {
        const Value& item = messages->asArray()[index];
        if (!item.isObject()) {
            return invalid("messages[" + std::to_string(index) + "] must be an object");
        }
        const auto& message_object = item.asObject();
        for (const auto& [name, value] : message_object) {
            (void)value;
            if (name != "role" && name != "content" && name != "name" &&
                name != "tool_calls" && name != "tool_call_id") {
                return invalid("messages[" + std::to_string(index) + "] contains unknown field '" +
                               name + "'");
            }
        }
        const Value* role = requireField(message_object, "role", &error);
        if (role == nullptr) {
            return invalid("messages[" + std::to_string(index) + "]: " + error);
        }
        if (!role->isString() ||
            (role->asString() != "system" && role->asString() != "user" &&
             role->asString() != "assistant" && role->asString() != "tool")) {
            return invalid("messages[" + std::to_string(index) +
                           "].role must be system, user, assistant, or tool");
        }

        const Value* content = item.find("content");
        const Value* tool_calls = item.find("tool_calls");
        if (tool_calls != nullptr &&
            (role->asString() != "assistant" || !tool_calls->isArray())) {
            return invalid("messages[" + std::to_string(index) +
                           "].tool_calls must be an array on an assistant message");
        }

        if (role->asString() == "assistant") {
            if (content != nullptr && !content->isString() && !content->isNull()) {
                return invalid("messages[" + std::to_string(index) +
                               "].content must be a string or null for assistant messages");
            }
            const bool has_content = content != nullptr && content->isString();
            const bool has_tool_calls = tool_calls != nullptr && !tool_calls->asArray().empty();
            if (!has_content && !has_tool_calls) {
                return invalid("messages[" + std::to_string(index) +
                               "] assistant message requires content or tool_calls");
            }
        } else {
            if (content == nullptr || !content->isString()) {
                return invalid("messages[" + std::to_string(index) +
                               "].content must be a string");
            }
        }

        const Value* tool_call_id = item.find("tool_call_id");
        if (role->asString() == "tool") {
            if (tool_call_id == nullptr || !tool_call_id->isString() ||
                tool_call_id->asString().empty()) {
                return invalid("messages[" + std::to_string(index) +
                               "].tool_call_id must be a non-empty string on a tool message");
            }
        } else if (tool_call_id != nullptr) {
            return invalid("messages[" + std::to_string(index) +
                           "].tool_call_id is only valid on a tool message");
        }

        request.messages.push_back(ChatMessage{
            role->asString(),
            content != nullptr && content->isString() ? content->asString() : std::string{}});
    }

    if (const Value* stream = parsed.value().find("stream")) {
        if (!stream->isBool()) {
            return invalid("stream must be a boolean");
        }
        request.stream = stream->asBool();
    }
    if (const Value* max_tokens = parsed.value().find("max_tokens")) {
        if (!max_tokens->isNumber() || !isInteger(max_tokens->asNumber()) ||
            max_tokens->asNumber() <= 0.0 || max_tokens->asNumber() > 32768.0) {
            return invalid("max_tokens must be an integer from 1 to 32768");
        }
        request.max_tokens = static_cast<int>(max_tokens->asNumber());
    }
    if (const Value* temperature = parsed.value().find("temperature")) {
        if (!temperature->isNumber() || temperature->asNumber() < 0.0 ||
            temperature->asNumber() > 2.0) {
            return invalid("temperature must be between 0 and 2");
        }
        request.temperature = temperature->asNumber();
    }
    if (const Value* top_p = parsed.value().find("top_p")) {
        if (!top_p->isNumber() || top_p->asNumber() < 0.0 || top_p->asNumber() > 1.0) {
            return invalid("top_p must be between 0 and 1");
        }
        request.top_p = top_p->asNumber();
    }
    if (const Value* stop = parsed.value().find("stop")) {
        if (stop->isString()) {
            request.stop.push_back(stop->asString());
        } else if (stop->isArray()) {
            if (stop->asArray().size() > 4U) {
                return invalid("stop may contain at most four strings");
            }
            for (const Value& item : stop->asArray()) {
                if (!item.isString()) {
                    return invalid("every stop array entry must be a string");
                }
                request.stop.push_back(item.asString());
            }
        } else {
            return invalid("stop must be a string or string array");
        }
    }
    if (const Value* user = parsed.value().find("user")) {
        if (!user->isString() || user->asString().empty()) {
            return invalid("user must be a non-empty string");
        }
        request.user = user->asString();
    }
    bool has_tools = false;
    if (const Value* tools = parsed.value().find("tools")) {
        if (!tools->isArray()) {
            return invalid("tools must be an array");
        }
        if (tools->asArray().size() > 128U) {
            return invalid("tools may contain at most 128 entries");
        }
        for (std::size_t index = 0; index < tools->asArray().size(); ++index) {
            const Value& tool = tools->asArray()[index];
            if (!tool.isObject()) {
                return invalid("tools[" + std::to_string(index) + "] must be an object");
            }
            const Value* type = tool.find("type");
            const Value* function = tool.find("function");
            if (type == nullptr || !type->isString() || type->asString() != "function" ||
                function == nullptr || !function->isObject()) {
                return invalid("tools entries must be type=function with a function object");
            }
            const Value* name = function->find("name");
            if (name == nullptr || !name->isString() || name->asString().empty()) {
                return invalid("tools function.name must be a non-empty string");
            }
        }
        has_tools = !tools->asArray().empty();
    }

    if (const Value* tool_choice = parsed.value().find("tool_choice")) {
        if (tool_choice->isString()) {
            const auto& choice = tool_choice->asString();
            if (choice != "none" && choice != "auto" && choice != "required") {
                return invalid("tool_choice string must be none, auto, or required");
            }
            if ((choice == "auto" || choice == "required") && !has_tools) {
                return invalid("tool_choice requires a non-empty tools array");
            }
        } else if (tool_choice->isObject()) {
            if (!has_tools) return invalid("tool_choice object requires a non-empty tools array");
            const Value* type = tool_choice->find("type");
            const Value* function = tool_choice->find("function");
            if (type == nullptr || !type->isString() || type->asString() != "function" ||
                function == nullptr || !function->isObject()) {
                return invalid("tool_choice object must select a function");
            }
            const Value* name = function->find("name");
            if (name == nullptr || !name->isString() || name->asString().empty()) {
                return invalid("tool_choice function.name must be a non-empty string");
            }
        } else {
            return invalid("tool_choice must be a string or object");
        }
    }
    // A backend must understand the tools schema even when tool_choice=none,
    // because the raw OpenAI request is forwarded unchanged.
    request.requires_tools = has_tools;

    if (const Value* stream_options = parsed.value().find("stream_options")) {
        if (!stream_options->isObject()) {
            return invalid("stream_options must be an object");
        }
        for (const auto& [name, value] : stream_options->asObject()) {
            if (name != "include_usage") {
                return invalid("stream_options contains unknown field '" + name + "'");
            }
            if (!value.isBool()) {
                return invalid("stream_options.include_usage must be a boolean");
            }
            request.include_usage = value.asBool();
        }
    }

    return request;
}

std::size_t estimateInputTokens(const ChatCompletionRequest& request) {
    std::size_t bytes = 0U;
    for (const auto& message : request.messages) {
        bytes += message.role.size() + message.content.size() + 4U;
    }
    // Heuristic estimator: roughly 4 UTF-8 bytes/characters per token for
    // routing pressure. This is deliberately not presented as tokenizer truth.
    return bytes / 4U + 1U;
}

std::string prefixCacheKey(const ChatCompletionRequest& request) {
    std::string prefix;
    for (const auto& message : request.messages) {
        if (message.role != "system") {
            break;
        }
        prefix.append(message.role);
        prefix.push_back('\0');
        prefix.append(message.content);
        prefix.push_back('\0');
    }
    if (prefix.empty()) {
        return {};
    }
    std::uint64_t hash = 1469598103934665603ULL;
    for (char character : prefix) {
        const auto byte = static_cast<unsigned char>(character);
        hash ^= static_cast<std::uint64_t>(byte);
        hash *= 1099511628211ULL;
    }
    std::ostringstream output;
    output << "fnv1a64:" << std::hex << std::setw(16) << std::setfill('0') << hash;
    return output.str();
}

namespace {

constexpr std::size_t kPrefixBlockBytes = 64U;
constexpr std::uint64_t kFnvOffsetBasis = 1469598103934665603ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

std::uint64_t fnv1a64Append(std::uint64_t hash, std::string_view bytes) {
    for (char character : bytes) {
        hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(character));
        hash *= kFnvPrime;
    }
    return hash;
}

}  // namespace

std::vector<std::uint64_t> prefixCacheBlocks(const ChatCompletionRequest& request) {
    // Render every message (not only system turns) with role and NUL separators
    // so "user:ab" + "assistant:c" cannot alias "user:abc". The separators are
    // part of the hashed byte stream, which keeps the chain stable across
    // refactors as long as this render function is untouched.
    std::string rendered;
    for (const auto& message : request.messages) {
        rendered.append(message.role);
        rendered.push_back('\0');
        rendered.append(message.content);
        rendered.push_back('\0');
    }
    if (rendered.empty()) {
        return {};
    }

    std::vector<std::uint64_t> blocks;
    blocks.reserve(rendered.size() / kPrefixBlockBytes + 1U);
    std::uint64_t previous = kFnvOffsetBasis;
    for (std::size_t offset = 0U; offset < rendered.size(); offset += kPrefixBlockBytes) {
        const std::size_t length =
            std::min(kPrefixBlockBytes, rendered.size() - offset);
        std::uint64_t hash = fnv1a64Append(previous, std::string_view(rendered).substr(offset, length));
        blocks.push_back(hash);
        previous = hash;
    }
    return blocks;
}

std::string lastUserContent(const ChatCompletionRequest& request) {
    for (auto iterator = request.messages.rbegin(); iterator != request.messages.rend();
         ++iterator) {
        if (iterator->role == "user") {
            return iterator->content;
        }
    }
    return request.messages.empty() ? std::string{} : request.messages.back().content;
}

std::string makeChatCompletionResponse(const ChatCompletionRequest& request,
                                       std::string content, std::string request_id,
                                       std::int64_t created_at) {
    Value::Object assistant_message;
    assistant_message.emplace("role", Value("assistant"));
    assistant_message.emplace("content", Value(std::move(content)));

    Value::Object choice;
    choice.emplace("index", Value(std::int64_t{0}));
    choice.emplace("message", Value(std::move(assistant_message)));
    choice.emplace("finish_reason", Value("stop"));

    const std::int64_t prompt_tokens =
        static_cast<std::int64_t>(lastUserContent(request).size() / 4U + 1U);
    const std::int64_t completion_tokens = 8;
    Value::Object usage;
    usage.emplace("prompt_tokens", Value(prompt_tokens));
    usage.emplace("completion_tokens", Value(completion_tokens));
    usage.emplace("total_tokens", Value(prompt_tokens + completion_tokens));

    Value::Object root;
    root.emplace("id", Value(std::move(request_id)));
    root.emplace("object", Value("chat.completion"));
    root.emplace("created", Value(created_at));
    root.emplace("model", Value(request.model));
    root.emplace("choices", Value(Value::Array{Value(std::move(choice))}));
    root.emplace("usage", Value(std::move(usage)));
    return json::stringify(Value(std::move(root)));
}


std::string makeChatCompletionChunk(const ChatCompletionRequest& request,
                                    std::string content, std::string request_id,
                                    std::int64_t created_at, bool include_role,
                                    std::optional<std::string> finish_reason) {
    Value::Object delta;
    if (include_role) {
        delta.emplace("role", Value("assistant"));
    }
    if (!content.empty()) {
        delta.emplace("content", Value(std::move(content)));
    }

    Value::Object choice;
    choice.emplace("index", Value(std::int64_t{0}));
    choice.emplace("delta", Value(std::move(delta)));
    if (finish_reason.has_value()) {
        choice.emplace("finish_reason", Value(std::move(*finish_reason)));
    } else {
        choice.emplace("finish_reason", Value(nullptr));
    }

    Value::Object root;
    root.emplace("id", Value(std::move(request_id)));
    root.emplace("object", Value("chat.completion.chunk"));
    root.emplace("created", Value(created_at));
    root.emplace("model", Value(request.model));
    root.emplace("choices", Value(Value::Array{Value(std::move(choice))}));
    return json::stringify(Value(std::move(root)));
}

std::string makeChatCompletionUsageChunk(const ChatCompletionRequest& request,
                                         std::string request_id,
                                         std::int64_t created_at,
                                         std::int64_t completion_tokens) {
    const std::int64_t prompt_tokens =
        static_cast<std::int64_t>(lastUserContent(request).size() / 4U + 1U);
    Value::Object usage;
    usage.emplace("prompt_tokens", Value(prompt_tokens));
    usage.emplace("completion_tokens", Value(completion_tokens));
    usage.emplace("total_tokens", Value(prompt_tokens + completion_tokens));

    Value::Object root;
    root.emplace("id", Value(std::move(request_id)));
    root.emplace("object", Value("chat.completion.chunk"));
    root.emplace("created", Value(created_at));
    root.emplace("model", Value(request.model));
    root.emplace("choices", Value(Value::Array{}));
    root.emplace("usage", Value(std::move(usage)));
    return json::stringify(Value(std::move(root)));
}

std::string makeErrorResponse(std::string message, std::string type, std::string code,
                              std::string request_id) {
    Value::Object error;
    error.emplace("message", Value(std::move(message)));
    error.emplace("type", Value(std::move(type)));
    error.emplace("code", Value(std::move(code)));
    error.emplace("request_id", Value(std::move(request_id)));

    Value::Object root;
    root.emplace("error", Value(std::move(error)));
    return json::stringify(Value(std::move(root)));
}

}  // namespace infergate::openai
