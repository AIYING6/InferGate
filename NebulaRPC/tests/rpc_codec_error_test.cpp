#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>

#include "nebula/base/status.h"
#include "nebula/net/buffer.h"
#include "nebula/rpc/rpc_codec.h"
#include "test_support.h"

namespace {

void writeUint32BigEndian(std::string* bytes, std::size_t offset, std::uint32_t value) {
    (*bytes)[offset] = static_cast<char>((value >> 24U) & 0xFFU);
    (*bytes)[offset + 1] = static_cast<char>((value >> 16U) & 0xFFU);
    (*bytes)[offset + 2] = static_cast<char>((value >> 8U) & 0xFFU);
    (*bytes)[offset + 3] = static_cast<char>(value & 0xFFU);
}

void writeUint64BigEndian(std::string* bytes, std::size_t offset, std::uint64_t value) {
    for (std::size_t index = 0; index < 8; ++index) {
        const unsigned int shift = static_cast<unsigned int>((7U - index) * 8U);
        (*bytes)[offset + index] = static_cast<char>((value >> shift) & 0xFFU);
    }
}

nebula::rpc::RpcFrame validRequest() {
    nebula::rpc::RpcFrame frame;
    frame.frame_type = nebula::rpc::FrameType::kRequest;
    frame.request_id = 99;
    frame.metadata = "meta";
    frame.payload = "payload";
    return frame;
}

bool decodeHasCode(const nebula::rpc::RpcCodec& codec, const std::string& bytes,
                   nebula::base::StatusCode code) {
    nebula::net::Buffer input;
    input.append(bytes);
    auto result = codec.tryDecode(&input);
    return !result.ok() && result.status().code() == code &&
           input.readableBytes() == bytes.size();
}

}  // namespace

int main() {
    using nebula::base::StatusCode;
    nebula::rpc::RpcCodec codec;

    auto valid_encoded_result = codec.encode(validRequest());
    NEBULA_CHECK(valid_encoded_result.ok());
    const std::string valid = valid_encoded_result.value();

    std::string bad_magic = valid;
    bad_magic[0] = 'X';
    NEBULA_CHECK(decodeHasCode(codec, bad_magic, StatusCode::kProtocolError));

    std::string bad_version = valid;
    bad_version[4] = static_cast<char>(2);
    NEBULA_CHECK(decodeHasCode(codec, bad_version, StatusCode::kProtocolError));

    std::string bad_type = valid;
    bad_type[5] = static_cast<char>(127);
    NEBULA_CHECK(decodeHasCode(codec, bad_type, StatusCode::kProtocolError));

    std::string bad_flags = valid;
    bad_flags[7] = static_cast<char>(1);
    NEBULA_CHECK(decodeHasCode(codec, bad_flags, StatusCode::kProtocolError));

    std::string bad_reserved = valid;
    writeUint64BigEndian(&bad_reserved, 24, 1);
    NEBULA_CHECK(decodeHasCode(codec, bad_reserved, StatusCode::kProtocolError));

    std::string zero_request_id = valid;
    writeUint64BigEndian(&zero_request_id, 8, 0);
    NEBULA_CHECK(decodeHasCode(codec, zero_request_id, StatusCode::kProtocolError));

    nebula::rpc::RpcFrame invalid_ping;
    invalid_ping.frame_type = nebula::rpc::FrameType::kPing;
    invalid_ping.request_id = 1;
    auto invalid_ping_result = codec.encode(invalid_ping);
    NEBULA_CHECK(!invalid_ping_result.ok());
    NEBULA_CHECK(invalid_ping_result.status().code() == StatusCode::kInvalidArgument);

    nebula::rpc::CodecLimits small_limits;
    small_limits.max_metadata_length = 4;
    small_limits.max_payload_length = 8;
    small_limits.max_buffered_bytes = 64;
    nebula::rpc::RpcCodec small_codec(small_limits);

    nebula::rpc::RpcFrame oversized = validRequest();
    oversized.metadata = "12345";
    auto oversized_encode = small_codec.encode(oversized);
    NEBULA_CHECK(!oversized_encode.ok());
    NEBULA_CHECK(oversized_encode.status().code() == StatusCode::kResourceExhausted);

    std::string oversized_header = valid;
    writeUint32BigEndian(&oversized_header, 16, 5);
    NEBULA_CHECK(decodeHasCode(small_codec, oversized_header, StatusCode::kResourceExhausted));

    std::string oversized_payload_header = valid;
    writeUint32BigEndian(&oversized_payload_header, 20, 9);
    NEBULA_CHECK(
        decodeHasCode(small_codec, oversized_payload_header, StatusCode::kResourceExhausted));

    nebula::net::Buffer too_large_buffer;
    too_large_buffer.append(std::string(65, 'x'));
    auto too_large_result = small_codec.tryDecode(&too_large_buffer);
    NEBULA_CHECK(!too_large_result.ok());
    NEBULA_CHECK(too_large_result.status().code() == StatusCode::kResourceExhausted);

    auto null_result = codec.tryDecode(nullptr);
    NEBULA_CHECK(!null_result.ok());
    NEBULA_CHECK(null_result.status().code() == StatusCode::kInvalidArgument);

    return EXIT_SUCCESS;
}
