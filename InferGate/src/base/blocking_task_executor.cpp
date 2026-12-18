#include "infergate/base/blocking_task_executor.h"

#include <stdexcept>
#include <utility>

namespace infergate::base {

BlockingTaskExecutor::BlockingTaskExecutor(std::size_t worker_count,
                                           std::size_t max_queue_size)
    : max_queue_size_(max_queue_size) {
    if (worker_count == 0U || max_queue_size_ == 0U) {
        throw std::invalid_argument("BlockingTaskExecutor sizes must be greater than zero");
    }
    workers_.reserve(worker_count);
    for (std::size_t i = 0; i < worker_count; ++i) {
        workers_.emplace_back([this] { runWorker(); });
    }
}

BlockingTaskExecutor::~BlockingTaskExecutor() { stop(); }

bool BlockingTaskExecutor::submit(std::function<void()> task) {
    if (!task) return false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || queue_.size() >= max_queue_size_) return false;
        queue_.push_back(std::move(task));
    }
    cv_.notify_one();
    return true;
}

void BlockingTaskExecutor::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) return;
        stopping_ = true;
    }
    cv_.notify_all();
    for (auto& worker : workers_) {
        if (worker.joinable()) worker.join();
    }
    workers_.clear();
}

std::size_t BlockingTaskExecutor::queued() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

void BlockingTaskExecutor::runWorker() {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (stopping_ && queue_.empty()) return;
            task = std::move(queue_.front());
            queue_.pop_front();
        }
        try {
            task();
        } catch (...) {
            // A blocking adapter task must not be able to terminate the worker
            // process. Callers are responsible for reporting operation-specific
            // errors through their completion path; this counter makes escaped
            // exceptions observable in tests and diagnostics.
            failed_tasks_.fetch_add(1U, std::memory_order_relaxed);
        }
    }
}

}  // namespace infergate::base
