#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "infergate/redis/redis_client.h"

int main() {
    using infergate::redis::encodeRespCommand;
    const std::string encoded = encodeRespCommand({"SET", "alpha", "hello world"});
    const std::string expected = "*3\r\n$3\r\nSET\r\n$5\r\nalpha\r\n$11\r\nhello world\r\n";
    if (encoded != expected) {
        std::cerr << "RESP 编码不匹配\n";
        return EXIT_FAILURE;
    }
    std::cout << "REDIS_RESP_OK\n";
    return EXIT_SUCCESS;
}
