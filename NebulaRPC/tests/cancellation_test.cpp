#include <cstdlib>
#include <thread>

#include "nebula/base/cancellation.h"
#include "test_support.h"

int main() {
    nebula::base::CancellationSource source;
    const auto token = source.token();
    NEBULA_CHECK(!token.isCancellationRequested());
    NEBULA_CHECK(source.requestCancellation());
    NEBULA_CHECK(token.isCancellationRequested());
    NEBULA_CHECK(!source.requestCancellation());

    nebula::base::CancellationSource cross_thread_source;
    const auto cross_thread_token = cross_thread_source.token();
    std::thread requester([&cross_thread_source] {
        (void)cross_thread_source.requestCancellation();
    });
    requester.join();
    NEBULA_CHECK(cross_thread_token.isCancellationRequested());
    return EXIT_SUCCESS;
}
