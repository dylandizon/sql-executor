#include "vec/exec/thread_pool.hpp"

#include <algorithm>
#include <exception>

namespace vec::exec {

ThreadPool::ThreadPool(size_t num_threads) {
    const size_t n = std::max<size_t>(1, num_threads);
    workers_.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        workers_.emplace_back(&ThreadPool::WorkerLoop, this);
    }
}

ThreadPool::~ThreadPool() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    for (auto& w : workers_) {
        if (w.joinable()) {
            w.join();
        }
    }
}

void ThreadPool::WorkerLoop() {
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [this]() { return stop_ || !tasks_.empty(); });
            if (stop_ && tasks_.empty()) {
                return;
            }
            task = std::move(tasks_.front());
            tasks_.pop();
        }
        task();
    }
}

void ThreadPool::ParallelRun(size_t num_workers, const std::function<void(size_t)>& fn) {
    if (num_workers <= 1) {
        if (num_workers == 1) {
            fn(0);
        }
        return;
    }
    std::vector<std::future<void>> futures;
    futures.reserve(num_workers);
    for (size_t i = 0; i < num_workers; ++i) {
        futures.push_back(Submit([&fn, i]() { fn(i); }));
    }
    std::exception_ptr first_err;
    for (auto& f : futures) {
        try {
            f.get();
        } catch (...) {
            if (!first_err) {
                first_err = std::current_exception();
            }
        }
    }
    if (first_err) {
        std::rethrow_exception(first_err);
    }
}

}  // namespace vec::exec
