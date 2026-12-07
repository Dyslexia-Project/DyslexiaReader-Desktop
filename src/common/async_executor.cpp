#include "dyslexia_reader/common/async_executor.hpp"

#include <stdexcept>

namespace dyslexia_reader::common {

bool CancellationToken::is_cancelled() const noexcept {
    return state_ != nullptr && state_->load(std::memory_order_relaxed);
}

CancellationSource::CancellationSource()
    : state_(std::make_shared<std::atomic_bool>(false)) {}

CancellationToken CancellationSource::token() const {
    return CancellationToken(state_);
}

void CancellationSource::cancel() noexcept {
    state_->store(true, std::memory_order_relaxed);
}

AsyncExecutor::AsyncExecutor(std::size_t threadCount) {
    if (threadCount == 0) {
        throw std::invalid_argument("AsyncExecutor requires at least one worker");
    }
    workers_.reserve(threadCount);
    for (std::size_t i = 0; i < threadCount; ++i) {
        workers_.emplace_back([this] { worker_loop(); });
    }
}

AsyncExecutor::~AsyncExecutor() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    ready_.notify_all();
    for (auto& worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
}

void AsyncExecutor::enqueue(std::function<void()> work) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) {
            throw std::runtime_error("AsyncExecutor is shutting down");
        }
        queue_.push_back(std::move(work));
    }
    ready_.notify_one();
}

void AsyncExecutor::worker_loop() {
    for (;;) {
        std::function<void()> work;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            ready_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (stopping_ && queue_.empty()) {
                return;
            }
            work = std::move(queue_.front());
            queue_.pop_front();
        }
        work();
    }
}

}  // namespace dyslexia_reader::common
