#include "infergate/telemetry/telemetry.h"

#include <array>
#include <fstream>
#include <iomanip>
#include <random>
#include <sstream>
#include <utility>

#include "infergate/json/value.h"

namespace infergate::telemetry {
namespace {

bool isLowerHex(std::string_view value) {
    if (value.empty()) return false;
    for (char c : value) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

std::string randomHex(std::size_t bytes) {
    std::random_device rd;
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (std::size_t i = 0; i < bytes; ++i) {
        out << std::setw(2) << (static_cast<unsigned int>(rd()) & 0xffU);
    }
    return out.str();
}

}  // namespace

std::string TraceContext::traceparent() const {
    return "00-" + trace_id + "-" + span_id + "-" + trace_flags;
}

std::optional<TraceContext> TraceContext::parseTraceparent(std::string_view value) {
    if (value.size() != 55U || value.substr(0, 3) != "00-" || value[35] != '-' ||
        value[52] != '-') return std::nullopt;
    TraceContext ctx;
    ctx.trace_id = std::string(value.substr(3, 32));
    ctx.span_id = std::string(value.substr(36, 16));
    ctx.trace_flags = std::string(value.substr(53, 2));
    if (!isLowerHex(ctx.trace_id) || !isLowerHex(ctx.span_id) || !isLowerHex(ctx.trace_flags)) {
        return std::nullopt;
    }
    if (ctx.trace_id == std::string(32, '0') || ctx.span_id == std::string(16, '0')) {
        return std::nullopt;
    }
    return ctx;
}

TraceContext TraceContext::generate() {
    TraceContext ctx;
    do { ctx.trace_id = randomHex(16); } while (ctx.trace_id == std::string(32, '0'));
    do { ctx.span_id = randomHex(8); } while (ctx.span_id == std::string(16, '0'));
    return ctx;
}

std::int64_t unixTimeMilliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string makeOtelGenAiAttributesJson(const TelemetryEvent& event) {
    infergate::json::Value::Object object;
    object["gen_ai.operation.name"] = "chat";
    if (!event.model.empty()) object["gen_ai.request.model"] = event.model;
    object["gen_ai.usage.input_tokens"] = static_cast<std::int64_t>(event.input_tokens);
    object["gen_ai.usage.output_tokens"] = static_cast<std::int64_t>(event.output_tokens);
    if (!event.backend_id.empty()) object["server.address"] = event.backend_id;
    object["infergate.request.id"] = event.request_id;
    object["infergate.request.state"] = event.state;
    return infergate::json::stringify(infergate::json::Value(std::move(object)));
}

std::string makeOtlpHttpTraceExportJson(const TelemetryEvent& event,
                                        std::string_view service_name) {
    using infergate::json::Value;

    const auto stringAttribute = [](std::string key, std::string value) {
        Value::Object any_value;
        any_value["stringValue"] = std::move(value);
        Value::Object attribute;
        attribute["key"] = std::move(key);
        attribute["value"] = std::move(any_value);
        return Value(std::move(attribute));
    };
    const auto intAttribute = [](std::string key, std::uint64_t value) {
        Value::Object any_value;
        // OTLP/JSON represents int64 values as decimal strings to avoid JSON
        // number precision loss above 2^53.
        any_value["intValue"] = std::to_string(value);
        Value::Object attribute;
        attribute["key"] = std::move(key);
        attribute["value"] = std::move(any_value);
        return Value(std::move(attribute));
    };
    const auto boolAttribute = [](std::string key, bool value) {
        Value::Object any_value;
        any_value["boolValue"] = value;
        Value::Object attribute;
        attribute["key"] = std::move(key);
        attribute["value"] = std::move(any_value);
        return Value(std::move(attribute));
    };

    Value::Array resource_attributes;
    resource_attributes.push_back(stringAttribute("service.name", std::string(service_name)));
    resource_attributes.push_back(stringAttribute("service.namespace", "infergate"));

    Value::Array span_attributes;
    span_attributes.push_back(stringAttribute("gen_ai.operation.name", "chat"));
    if (!event.model.empty()) {
        span_attributes.push_back(stringAttribute("gen_ai.request.model", event.model));
    }
    span_attributes.push_back(intAttribute("gen_ai.usage.input_tokens", event.input_tokens));
    span_attributes.push_back(intAttribute("gen_ai.usage.output_tokens", event.output_tokens));
    if (!event.backend_id.empty()) {
        span_attributes.push_back(stringAttribute("server.address", event.backend_id));
    }
    span_attributes.push_back(stringAttribute("infergate.request.id", event.request_id));
    span_attributes.push_back(stringAttribute("infergate.request.state", event.state));
    span_attributes.push_back(boolAttribute("infergate.request.degraded", event.degraded));
    if (event.ttft_ms.has_value()) {
        span_attributes.push_back(intAttribute("infergate.request.ttft_ms", *event.ttft_ms));
    }

    const std::uint64_t end_ms = event.timestamp_unix_ms > 0
        ? static_cast<std::uint64_t>(event.timestamp_unix_ms) : 0U;
    const std::uint64_t start_ms = end_ms >= event.latency_ms
        ? end_ms - event.latency_ms : 0U;

    Value::Object status;
    status["code"] = static_cast<std::int64_t>(event.state == "COMPLETED" ? 1 : 2);

    Value::Object span;
    span["traceId"] = event.trace.trace_id;
    span["spanId"] = event.trace.span_id;
    span["name"] = "gen_ai.chat";
    span["kind"] = static_cast<std::int64_t>(2);  // SPAN_KIND_SERVER
    span["startTimeUnixNano"] = std::to_string(start_ms * 1000000ULL);
    span["endTimeUnixNano"] = std::to_string(end_ms * 1000000ULL);
    span["attributes"] = std::move(span_attributes);
    span["status"] = std::move(status);

    Value::Array spans;
    spans.emplace_back(std::move(span));
    Value::Object scope;
    scope["name"] = "infergate.telemetry";
    scope["version"] = "1.8.6";
    Value::Object scope_spans;
    scope_spans["scope"] = std::move(scope);
    scope_spans["spans"] = std::move(spans);
    Value::Array scope_spans_array;
    scope_spans_array.emplace_back(std::move(scope_spans));

    Value::Object resource;
    resource["attributes"] = std::move(resource_attributes);
    Value::Object resource_spans;
    resource_spans["resource"] = std::move(resource);
    resource_spans["scopeSpans"] = std::move(scope_spans_array);
    Value::Array resource_spans_array;
    resource_spans_array.emplace_back(std::move(resource_spans));

    Value::Object root;
    root["resourceSpans"] = std::move(resource_spans_array);
    return infergate::json::stringify(Value(std::move(root)));
}

std::string TelemetryEvent::toJson() const {
    infergate::json::Value::Object object;
    object["timestamp_unix_ms"] = timestamp_unix_ms;
    object["request_id"] = request_id;
    object["trace_id"] = trace.trace_id;
    object["span_id"] = trace.span_id;
    object["traceparent"] = trace.traceparent();
    object["state"] = state;
    object["latency_ms"] = static_cast<std::int64_t>(latency_ms);
    if (ttft_ms.has_value()) object["ttft_ms"] = static_cast<std::int64_t>(*ttft_ms);
    object["output_events"] = static_cast<std::int64_t>(output_events);
    if (!backend_id.empty()) object["backend_id"] = backend_id;
    object["degraded"] = degraded;
    if (!model.empty()) object["model"] = model;
    object["input_tokens"] = static_cast<std::int64_t>(input_tokens);
    object["output_tokens"] = static_cast<std::int64_t>(output_tokens);
    if (!extra.empty()) object["extra"] = extra;
    object["otel_gen_ai"] = infergate::json::parse(makeOtelGenAiAttributesJson(*this)).value();
    return infergate::json::stringify(infergate::json::Value(std::move(object)));
}

BrokerRecord BrokerRecordEncoder::encode(std::string topic, const TelemetryEvent& event) {
    return BrokerRecord{std::move(topic), event.request_id, event.toJson()};
}

JsonlFileSink::JsonlFileSink(std::string path) : path_(std::move(path)) {}

nebula::base::Status JsonlFileSink::write(const TelemetryEvent& event) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::ofstream out(path_, std::ios::app);
    if (!out) return nebula::base::Status(nebula::base::StatusCode::kInternal, "Failed to open telemetry JSONL: " + path_);
    out << event.toJson() << '\n';
    if (!out) return nebula::base::Status(nebula::base::StatusCode::kInternal, "Failed to write telemetry JSONL: " + path_);
    return nebula::base::Status::okStatus();
}

AsyncTelemetryPipeline::AsyncTelemetryPipeline(std::shared_ptr<TelemetrySink> sink,
                                               std::size_t max_queue)
    : sink_(std::move(sink)), max_queue_(max_queue == 0U ? 1U : max_queue),
      worker_([this] { run(); }) {}

AsyncTelemetryPipeline::~AsyncTelemetryPipeline() { stop(); }

bool AsyncTelemetryPipeline::emit(TelemetryEvent event) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || queue_.size() >= max_queue_) {
        dropped_.fetch_add(1U);
        return false;
    }
    queue_.push_back(std::move(event));
    cv_.notify_one();
    return true;
}

void AsyncTelemetryPipeline::flush() {
    std::unique_lock<std::mutex> lock(mutex_);
    drained_cv_.wait(lock, [this] { return queue_.empty() && !worker_busy_; });
}

void AsyncTelemetryPipeline::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) return;
        stopping_ = true;
        cv_.notify_all();
    }
    if (worker_.joinable()) worker_.join();
}

void AsyncTelemetryPipeline::run() {
    for (;;) {
        TelemetryEvent event;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (queue_.empty() && stopping_) break;
            event = std::move(queue_.front());
            queue_.pop_front();
            worker_busy_ = true;
        }
        const auto status = sink_->write(event);
        if (status.ok()) written_.fetch_add(1U); else errors_.fetch_add(1U);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            worker_busy_ = false;
            if (queue_.empty()) drained_cv_.notify_all();
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    worker_busy_ = false;
    drained_cv_.notify_all();
}

}  // namespace infergate::telemetry
