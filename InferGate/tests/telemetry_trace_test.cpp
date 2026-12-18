#include <iostream>
#include "infergate/telemetry/telemetry.h"

int main() {
    using infergate::telemetry::TraceContext;
    auto ctx = TraceContext::generate();
    if (ctx.trace_id.size() != 32U || ctx.span_id.size() != 16U) return 1;
    auto parsed = TraceContext::parseTraceparent(ctx.traceparent());
    if (!parsed || parsed->trace_id != ctx.trace_id || parsed->span_id != ctx.span_id) return 2;
    if (TraceContext::parseTraceparent("00-00000000000000000000000000000000-0000000000000000-01")) return 3;
    std::cout << "TELEMETRY_TRACE_OK\n";
    return 0;
}
