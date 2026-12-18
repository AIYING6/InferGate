#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "nebula/base/noncopyable.h"

namespace infergate::base {

/**
 * Bounded worker pool for blocking external I/O (for example synchronous Redis
 * commands). EventLoop code submits short tasks and receives completion via its
 * own queueInLoop callback.
 */
class BlockingTaskExecutor final : private nebula::base::NonCopyable {
  public:
    explicit BlockingTaskExecutor(std::size_t worker_count = 4U,
                                  std::size_t max_queue_size = 1024U);
    ~BlockingTaskExecutor();

    bool submit(std::function<void()> task);
    void stop();
    [[nodiscard]] std::size_t queued() const;
    [[nodiscard]] std::size_t failedTaskCount() const noexcept {
        return failed_tasks_.load(std::memory_order_relaxed);
    }

  private:
    void runWorker();

    const std::size_t max_queue_size_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::thread> workers_;
    bool stopping_{false};
    std::atomic_size_t failed_tasks_{0U};
};

}  // namespace infergate::base
