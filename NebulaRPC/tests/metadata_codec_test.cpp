#include <cstdlib>
#include <string>

#include "nebula/base/status.h"
#include "nebula/rpc/metadata_codec.h"
#include "test_support.h"

int main() {
    nebula::rpc::RequestMeta request;
    request.service = "S";
    request.method = "M";
    request.remaining_timeout_ms = 150;
    request.idempotent = true;
    request.caller = "C";

    auto encoded = nebula::rpc::MetadataCodec::encodeRequest(request);
    NEBULA_CHECK(encoded.ok());
    const std::string expected{
        static_cast<char>(0x0A), static_cast<char>(0x01), 'S',
        static_cast<char>(0x12), static_cast<char>(0x01), 'M',
        static_cast<char>(0x18), static_cast<char>(0x96), static_cast<char>(0x01),
        static_cast<char>(0x28), static_cast<char>(0x01),
        static_cast<char>(0x32), static_cast<char>(0x01), 'C'};
    NEBULA_CHECK(encoded.value() == expected);

    // 字段 7 是未来字段，当前解码器应该按 Protobuf 规则跳过。
    std::string with_unknown = encoded.value();
    with_unknown.append("\x3A\x03new", 5);
    auto decoded = nebula::rpc::MetadataCodec::decodeRequest(with_unknown);
    NEBULA_CHECK(decoded.ok());
    NEBULA_CHECK(decoded.value().service == "S");
    NEBULA_CHECK(decoded.value().method == "M");
    NEBULA_CHECK(decoded.value().remaining_timeout_ms == 150U);
    NEBULA_CHECK(decoded.value().idempotent);
    NEBULA_CHECK(decoded.value().caller == "C");

    nebula::rpc::ResponseMeta response;
    response.status_code = nebula::base::StatusCode::kUnavailable;
    response.error_message = "backend down";
    response.server_elapsed_us = 1234;
    auto response_bytes = nebula::rpc::MetadataCodec::encodeResponse(response);
    NEBULA_CHECK(response_bytes.ok());
    auto response_decoded = nebula::rpc::MetadataCodec::decodeResponse(response_bytes.value());
    NEBULA_CHECK(response_decoded.ok());
    NEBULA_CHECK(response_decoded.value().status_code ==
                 nebula::base::StatusCode::kUnavailable);
    NEBULA_CHECK(response_decoded.value().error_message == "backend down");
    NEBULA_CHECK(response_decoded.value().server_elapsed_us == 1234U);

    auto missing_method = nebula::rpc::MetadataCodec::decodeRequest("\x0A\x01S");
    NEBULA_CHECK(!missing_method.ok());
    NEBULA_CHECK(missing_method.status().code() == nebula::base::StatusCode::kProtocolError);

    const std::string truncated_bytes{
        static_cast<char>(0x0A), static_cast<char>(0x05), 'a', 'b', 'c'};
    auto truncated = nebula::rpc::MetadataCodec::decodeRequest(truncated_bytes);
    NEBULA_CHECK(!truncated.ok());
    return EXIT_SUCCESS;
}
