#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "infergate/http/http_parser.h"
#include "infergate/json/value.h"
#include "nebula/net/buffer.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size > (1U << 20U)) {
        return 0;
    }

    const std::string_view input(reinterpret_cast<const char*>(data), size);
    const auto parsed_json = infergate::json::parse(input);
    if (parsed_json.ok()) {
        const std::string encoded = infergate::json::stringify(parsed_json.value());
        (void)infergate::json::parse(encoded);
    }

    nebula::net::Buffer request_buffer(size + 1U);
    request_buffer.append(input);
    infergate::http::HttpRequest request;
    std::string error;
    infergate::http::HttpRequestParser request_parser({64U * 1024U, 256U * 1024U, 128U, 16U * 1024U});
    (void)request_parser.parse(&request_buffer, &request, &error);

    nebula::net::Buffer response_buffer(size + 1U);
    response_buffer.append(input);
    infergate::http::HttpResponse response;
    error.clear();
    infergate::http::HttpResponseParser response_parser({64U * 1024U, 256U * 1024U, 128U, 16U * 1024U});
    (void)response_parser.parse(&response_buffer, &response, &error);
    return 0;
}
