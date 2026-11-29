#pragma once

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <future>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

namespace vec::exec {

/// Fixed-size worker thread pool for morsel-driven parallel pipeline execution.
class ThreadPool {
public:
    explicit ThreadPool(size_t num_threads);
    ~ThreadPool();

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    size_t Size() const noexcept { return workers_.size(); }

    /// Submits a task and returns a future for completion/exception propagation.
    template <typename Fn>
    std::future<void> Submit(Fn&& fn) {
        auto task = std::make_shared<std::packaged_task<void()>>(std::forward<Fn>(fn));
        std::future<void> fut = task->get_future();
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!stop_) {
                tasks_.emplace([task]() { (*task)(); });
            }
        }
        cv_.notify_one();
        return fut;
    }

    /// Runs `fn(worker_id)` across `num_workers` tasks (using the pool + calling thread if needed)
    /// and blocks until all complete, rethrowing the first exception if any.
    void ParallelRun(size_t num_workers, const std::function<void(size_t)>& fn);

private:
    void WorkerLoop();

    std::vector<std::thread> workers_;
    std::queue<std::function<void()>> tasks_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_{false};
};

}  // namespace vec::exec
