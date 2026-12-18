#include <cstdio>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include "infergate/telemetry/telemetry.h"

int main() {
    const std::string path = "/tmp/infergate-telemetry-test.jsonl";
    std::remove(path.c_str());
    auto sink = std::make_shared<infergate::telemetry::JsonlFileSink>(path);
    infergate::telemetry::AsyncTelemetryPipeline pipeline(sink, 8U);
    infergate::telemetry::TelemetryEvent event;
    event.timestamp_unix_ms = infergate::telemetry::unixTimeMilliseconds();
    event.request_id = "req_test";
    event.trace = infergate::telemetry::TraceContext::generate();
    event.state = "COMPLETED";
    event.latency_ms = 12U;
    event.ttft_ms = 4U;
    event.backend_id = "backend-a";
    event.model = "demo-model";
    event.input_tokens = 10U;
    event.output_tokens = 3U;
    if (!pipeline.emit(event)) return 1;
    pipeline.flush();
    if (pipeline.written() != 1U || pipeline.errors() != 0U) return 2;
    std::ifstream in(path);
    std::string line;
    std::getline(in, line);
    if (line.find("\"request_id\":\"req_test\"") == std::string::npos) return 3;
    if (line.find("gen_ai.operation.name") == std::string::npos) return 4;
    const auto record = infergate::telemetry::BrokerRecordEncoder::encode("infergate.audit", event);
    if (record.topic != "infergate.audit" || record.key != "req_test" || record.value.empty()) return 5;
    std::cout << "TELEMETRY_PIPELINE_OK\n";
    return 0;
}
