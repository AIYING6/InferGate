#include <cstddef>
#include <cstdint>
#include <string_view>

#include "nebula/net/buffer.h"
#include "nebula/rpc/rpc_codec.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size > (1U << 20U)) {
        return 0;
    }
    nebula::net::Buffer buffer(size + 1U);
    buffer.append(std::string_view(reinterpret_cast<const char*>(data), size));
    nebula::rpc::RpcCodec codec;
    (void)codec.tryDecode(&buffer);
    return 0;
}
