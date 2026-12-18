#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <thread>

#include "infergate/base/blocking_task_executor.h"

int main() {
    infergate::base::BlockingTaskExecutor executor(1U, 8U);
    if (!executor.submit([] { throw std::runtime_error("expected test exception"); })) {
        return EXIT_FAILURE;
    }
    if (!executor.submit([] {})) return EXIT_FAILURE;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (executor.failedTaskCount() == 0U && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    executor.stop();
    if (executor.failedTaskCount() != 1U) {
        std::cerr << "escaped task exception was not isolated\n";
        return EXIT_FAILURE;
    }
    std::cout << "BLOCKING_TASK_EXECUTOR_EXCEPTION_OK\n";
    return EXIT_SUCCESS;
}
