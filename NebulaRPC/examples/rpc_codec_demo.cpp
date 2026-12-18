#include <cstdlib>
#include <iostream>
#include <string>

#include "nebula/net/buffer.h"
#include "nebula/rpc/rpc_codec.h"
#include "nebula/rpc/wire_protocol.h"

int main() {
    nebula::rpc::RpcCodec codec;

    nebula::rpc::RpcFrame request;
    request.frame_type = nebula::rpc::FrameType::kRequest;
    request.request_id = 42;
    request.metadata = "service=DemoService;method=Echo";
    request.payload = "hello-rpc-codec";

    auto encoded = codec.encode(request);
    if (!encoded.ok()) {
        std::cerr << "编码失败: " << encoded.status().toString() << '\n';
        return EXIT_FAILURE;
    }

    std::cout << "编码成功，总字节数: " << encoded.value().size() << '\n';
    std::cout << "前 32 字节是固定头部，后面依次是 metadata 和 payload。\n";

    nebula::net::Buffer input;
    const std::size_t split = encoded.value().size() / 2;
    input.append(encoded.value().data(), split);

    auto first_try = codec.tryDecode(&input);
    if (!first_try.ok()) {
        std::cerr << "第一次解码发生协议错误: " << first_try.status().toString() << '\n';
        return EXIT_FAILURE;
    }
    if (first_try.value().state == nebula::rpc::DecodeState::kNeedMoreData) {
        std::cout << "只收到前半段：数据不足，Codec 保留 Buffer，等待剩余字节。\n";
    }

    input.append(encoded.value().data() + split, encoded.value().size() - split);
    auto second_try = codec.tryDecode(&input);
    if (!second_try.ok() || !second_try.value().frame.has_value()) {
        std::cerr << "完整帧解码失败\n";
        return EXIT_FAILURE;
    }

    const auto& frame = *second_try.value().frame;
    std::cout << "完整帧解析成功:\n"
              << "  type       = " << nebula::rpc::frameTypeName(frame.frame_type) << '\n'
              << "  request_id = " << frame.request_id << '\n'
              << "  metadata   = " << frame.metadata << '\n'
              << "  payload    = " << frame.payload << '\n';
    return EXIT_SUCCESS;
}
