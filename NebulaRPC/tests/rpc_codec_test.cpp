#include <cstdint>
#include <cstdlib>
#include <string>

#include "nebula/net/buffer.h"
#include "nebula/rpc/rpc_codec.h"
#include "nebula/rpc/wire_protocol.h"
#include "test_support.h"

namespace {

nebula::rpc::RpcFrame makeRequest() {
    nebula::rpc::RpcFrame frame;
    frame.frame_type = nebula::rpc::FrameType::kRequest;
    frame.request_id = 0x0102030405060708ULL;
    frame.metadata = std::string("meta\0binary", 11);
    frame.payload = std::string("payload\0bytes", 13);
    return frame;
}

}  // namespace

int main() {
    using nebula::rpc::DecodeState;
    using nebula::rpc::RpcCodec;

    RpcCodec codec;
    const auto original = makeRequest();
    auto encoded_result = codec.encode(original);
    NEBULA_CHECK(encoded_result.ok());

    const std::string encoded = encoded_result.value();
    NEBULA_CHECK(encoded.size() == nebula::rpc::kWireHeaderSize + original.metadata.size() +
                                        original.payload.size());
    NEBULA_CHECK(encoded.substr(0, 4) == "NBRP");
    NEBULA_CHECK(static_cast<unsigned char>(encoded[4]) == 1U);
    NEBULA_CHECK(static_cast<unsigned char>(encoded[5]) == 1U);
    NEBULA_CHECK(static_cast<unsigned char>(encoded[8]) == 0x01U);
    NEBULA_CHECK(static_cast<unsigned char>(encoded[15]) == 0x08U);

    nebula::net::Buffer input;
    input.append(encoded);
    auto decoded_result = codec.tryDecode(&input);
    NEBULA_CHECK(decoded_result.ok());
    NEBULA_CHECK(decoded_result.value().state == DecodeState::kFrameReady);
    NEBULA_CHECK(decoded_result.value().frame.has_value());

    const auto& decoded = *decoded_result.value().frame;
    NEBULA_CHECK(decoded.version == original.version);
    NEBULA_CHECK(decoded.frame_type == original.frame_type);
    NEBULA_CHECK(decoded.flags == original.flags);
    NEBULA_CHECK(decoded.request_id == original.request_id);
    NEBULA_CHECK(decoded.metadata == original.metadata);
    NEBULA_CHECK(decoded.payload == original.payload);
    NEBULA_CHECK(input.readableBytes() == 0);

    nebula::rpc::RpcFrame ping;
    ping.frame_type = nebula::rpc::FrameType::kPing;
    ping.request_id = 0;
    auto ping_encoded = codec.encode(ping);
    NEBULA_CHECK(ping_encoded.ok());

    nebula::net::Buffer ping_input;
    ping_input.append(ping_encoded.value());
    auto ping_decoded = codec.tryDecode(&ping_input);
    NEBULA_CHECK(ping_decoded.ok());
    NEBULA_CHECK(ping_decoded.value().frame->frame_type == nebula::rpc::FrameType::kPing);
    NEBULA_CHECK(ping_decoded.value().frame->request_id == 0);

    NEBULA_CHECK(nebula::rpc::frameTypeName(nebula::rpc::FrameType::kResponse) == "RESPONSE");
    return EXIT_SUCCESS;
}
