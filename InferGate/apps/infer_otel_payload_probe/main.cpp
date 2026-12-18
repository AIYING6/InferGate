#include <cstdlib>
#include <iostream>
#include <string>

#include "infergate/telemetry/telemetry.h"

int main(int argc, char* argv[]) {
    infergate::telemetry::TelemetryEvent event;
    event.timestamp_unix_ms = infergate::telemetry::unixTimeMilliseconds();
    event.request_id = argc > 1 ? argv[1] : "otel-reality-probe";
    event.trace = infergate::telemetry::TraceContext::generate();
    event.state = "COMPLETED";
    event.latency_ms = 17U;
    event.ttft_ms = 5U;
    event.output_events = 2U;
    event.backend_id = "external-backend";
    event.model = argc > 2 ? argv[2] : "external-model";
    event.input_tokens = 12U;
    event.output_tokens = 4U;
    const std::string service = argc > 3 ? argv[3] : "infergate-otel-probe";
    std::cout << infergate::telemetry::makeOtlpHttpTraceExportJson(event, service) << '\n';
    return EXIT_SUCCESS;
}
