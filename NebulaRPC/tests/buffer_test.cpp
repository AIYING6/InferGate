#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <string>

#include "nebula/net/buffer.h"
#include "nebula/net/socket.h"
#include "test_support.h"

int main() {
    nebula::net::Buffer buffer(8);
    NEBULA_CHECK(buffer.readableBytes() == 0);

    buffer.append("hello");
    NEBULA_CHECK(buffer.readableBytes() == 5);
    NEBULA_CHECK(buffer.retrieveAsString(2) == "he");
    NEBULA_CHECK(buffer.readableBytes() == 3);

    buffer.append("-nebula-long-message");
    NEBULA_CHECK(buffer.retrieveAllAsString() == "llo-nebula-long-message");
    NEBULA_CHECK(buffer.readableBytes() == 0);

    const std::uint32_t header = 0x01020304U;
    buffer.append("body");
    buffer.prepend(&header, sizeof(header));
    NEBULA_CHECK(buffer.readableBytes() == sizeof(header) + 4);
    buffer.retrieve(sizeof(header));
    NEBULA_CHECK(    buffer.retrieveAllAsString() == "body");

    // Regression: writing to a socket whose peer already closed must report
    // EPIPE instead of raising SIGPIPE and killing the process (found by
    // nebula_pool_bench under reconnect load).
    int fds[2] = {-1, -1};
    NEBULA_CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    NEBULA_CHECK(::close(fds[1]) == 0);
    buffer.append("to-closed-peer");
    int saved_errno = 0;
    NEBULA_CHECK(buffer.writeFd(fds[0], &saved_errno) == -1);
    NEBULA_CHECK(saved_errno == EPIPE);
    errno = 0;
    NEBULA_CHECK(nebula::net::sendNoSigPipe(fds[0], "x", 1) == -1);
    NEBULA_CHECK(errno == EPIPE);
    NEBULA_CHECK(::close(fds[0]) == 0);

    return EXIT_SUCCESS;
}
