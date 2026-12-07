#pragma once

#include <condition_variable>
#include <atomic>
#include <cstddef>
#include <deque>
#include <exception>
#include <future>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace dyslexia_reader::common {

class CancellationToken {
public:
    bool is_cancelled() const noexcept;

private:
    friend class CancellationSource;
    explicit CancellationToken(std::shared_ptr<std::atomic_bool> state)
        : state_(std::move(state)) {}
    std::shared_ptr<std::atomic_bool> state_;
};

class CancellationSource {
public:
    CancellationSource();
    CancellationToken token() const;
    void cancel() noexcept;

private:
    std::shared_ptr<std::atomic_bool> state_;
};

template <typename Result>
struct AsyncTask {
    std::future<Result> result;
    CancellationSource cancellation;
};

class AsyncExecutor final {
public:
    explicit AsyncExecutor(std::size_t threadCount = 1);
    ~AsyncExecutor();
    AsyncExecutor(const AsyncExecutor&) = delete;
    AsyncExecutor& operator=(const AsyncExecutor&) = delete;

    template <typename Function>
    auto submit(Function&& function)
        -> AsyncTask<std::invoke_result_t<Function, CancellationToken>> {
        using Result = std::invoke_result_t<Function, CancellationToken>;
        CancellationSource source;
        auto promise = std::make_shared<std::promise<Result>>();
        auto future = promise->get_future();
        const auto token = source.token();
        auto work = [promise, token,
                     callable = std::forward<Function>(function)]() mutable {
            try {
                if constexpr (std::is_void_v<Result>) {
                    callable(token);
                    promise->set_value();
                } else {
                    promise->set_value(callable(token));
                }
            } catch (...) {
                promise->set_exception(std::current_exception());
            }
        };
        enqueue(std::move(work));
        return {std::move(future), std::move(source)};
    }

private:
    void enqueue(std::function<void()> work);
    void worker_loop();

    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::thread> workers_;
    bool stopping_ = false;
};

}  // namespace dyslexia_reader::common
