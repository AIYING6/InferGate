#include <iostream>
#include "infergate/telemetry/telemetry.h"

int main() {
    infergate::telemetry::TelemetryEvent event;
    event.timestamp_unix_ms = infergate::telemetry::unixTimeMilliseconds();
    event.request_id = "req_demo_1";
    event.trace = infergate::telemetry::TraceContext::generate();
    event.state = "COMPLETED";
    event.latency_ms = 87;
    event.ttft_ms = 23;
    event.output_events = 7;
    event.backend_id = "gpu-a";
    event.model = "llama-demo";
    event.input_tokens = 128;
    event.output_tokens = 42;
    const auto record = infergate::telemetry::BrokerRecordEncoder::encode("infergate.audit", event);
    std::cout << "traceparent=" << event.trace.traceparent() << '\n';
    std::cout << "record_topic=" << record.topic << '\n';
    std::cout << "kafka_key=" << record.key << '\n';
    std::cout << "event=" << record.value << '\n';
    return 0;
}
