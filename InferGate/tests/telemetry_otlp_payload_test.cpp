#include <cstdlib>
#include <string>

#include "infergate/json/value.h"
#include "infergate/telemetry/telemetry.h"
#include "test_support.h"

int main() {
    infergate::telemetry::TelemetryEvent event;
    event.timestamp_unix_ms = 1'700'000'000'123LL;
    event.request_id = "req-otlp-test";
    event.trace.trace_id = "0123456789abcdef0123456789abcdef";
    event.trace.span_id = "0123456789abcdef";
    event.state = "COMPLETED";
    event.latency_ms = 25U;
    event.ttft_ms = 7U;
    event.backend_id = "backend-a";
    event.model = "demo-model";
    event.input_tokens = 42U;
    event.output_tokens = 9U;

    const std::string payload =
        infergate::telemetry::makeOtlpHttpTraceExportJson(event, "infergate-test");
    const auto parsed = infergate::json::parse(payload);
    INFERGATE_CHECK(parsed.ok());
    INFERGATE_CHECK(parsed.value().isObject());
    const auto* resource_spans = parsed.value().find("resourceSpans");
    INFERGATE_CHECK(resource_spans != nullptr && resource_spans->isArray());
    INFERGATE_CHECK(resource_spans->asArray().size() == 1U);
    const auto& resource_span = resource_spans->asArray().front();
    const auto* scope_spans = resource_span.find("scopeSpans");
    INFERGATE_CHECK(scope_spans != nullptr && scope_spans->isArray());
    const auto* spans = scope_spans->asArray().front().find("spans");
    INFERGATE_CHECK(spans != nullptr && spans->isArray());
    const auto& span = spans->asArray().front();
    INFERGATE_CHECK(span.find("traceId") != nullptr);
    INFERGATE_CHECK(span.find("traceId")->asString() == event.trace.trace_id);
    INFERGATE_CHECK(span.find("spanId")->asString() == event.trace.span_id);
    INFERGATE_CHECK(span.find("startTimeUnixNano")->isString());
    INFERGATE_CHECK(span.find("endTimeUnixNano")->isString());
    INFERGATE_CHECK(payload.find("gen_ai.operation.name") != std::string::npos);
    INFERGATE_CHECK(payload.find("gen_ai.usage.input_tokens") != std::string::npos);
    INFERGATE_CHECK(payload.find("service.name") != std::string::npos);
    return EXIT_SUCCESS;
}
