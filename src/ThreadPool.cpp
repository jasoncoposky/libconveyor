#include "libconveyor/detail/ThreadPool.hpp"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace libconveyor {

// Use a true persistent singleton to avoid destruction races
std::shared_ptr<ThreadPool> ThreadPool::get_shared_instance() {
    static auto* instance = new std::shared_ptr<ThreadPool>(std::make_shared<ThreadPool>());
    return *instance;
}

struct ThreadPool::Impl {
    size_t num_threads;
    std::mutex queue_mutex;
    std::condition_variable queue_cv;
    std::deque<std::function<void()>> tasks;
    std::vector<std::thread> workers;
    bool stop = false;

    explicit Impl(size_t threads) : num_threads(std::max<size_t>(4, threads)) {
        size_t total_workers = std::max<size_t>(32, num_threads * 2);
        workers.reserve(total_workers);
        for (size_t i = 0; i < total_workers; ++i) {
            workers.emplace_back([this]() {
                while (true) {
                    std::function<void()> task;
                    {
                        std::unique_lock<std::mutex> lock(queue_mutex);
                        queue_cv.wait(lock, [this]() {
                            return stop || !tasks.empty();
                        });
                        if (stop && tasks.empty()) {
                            return;
                        }
                        task = std::move(tasks.front());
                        tasks.pop_front();
                    }
                    task();
                }
            });
        }
    }

    ~Impl() {
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            stop = true;
        }
        queue_cv.notify_all();
        for (auto& w : workers) {
            if (w.joinable()) {
                w.join();
            }
        }
    }
};

ThreadPool::ThreadPool() {
    size_t threads = std::thread::hardware_concurrency();
    if (threads == 0) threads = 4;
    pimpl_ = std::make_unique<Impl>(threads);
}

ThreadPool::~ThreadPool() = default;

void ThreadPool::parallel_for(size_t first, size_t last, std::function<void(size_t, size_t)> fn) {
    if (!pimpl_ || first >= last) return;
    size_t total = last - first;
    size_t num_chunks = std::min(total, pimpl_->num_threads);
    if (num_chunks <= 1) {
        fn(first, last);
        return;
    }

    size_t chunk_size = (total + num_chunks - 1) / num_chunks;
    std::atomic<size_t> remaining{num_chunks - 1};
    std::mutex done_mutex;
    std::condition_variable done_cv;

    {
        std::lock_guard<std::mutex> lock(pimpl_->queue_mutex);
        for (size_t i = 1; i < num_chunks; ++i) {
            size_t b = first + i * chunk_size;
            size_t e = std::min(last, b + chunk_size);
            if (b >= e) {
                remaining.fetch_sub(1, std::memory_order_acq_rel);
                continue;
            }
            pimpl_->tasks.emplace_back([&fn, b, e, &remaining, &done_mutex, &done_cv]() {
                fn(b, e);
                if (remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    std::lock_guard<std::mutex> dlock(done_mutex);
                    done_cv.notify_one();
                }
            });
        }
    }
    pimpl_->queue_cv.notify_all();

    // Run chunk 0 inline on caller thread without changing caller CPU affinity
    fn(first, std::min(last, first + chunk_size));

    if (remaining.load(std::memory_order_acquire) > 0) {
        std::unique_lock<std::mutex> dlock(done_mutex);
        done_cv.wait(dlock, [&remaining]() {
            return remaining.load(std::memory_order_acquire) == 0;
        });
    }
}

void ThreadPool::submit_detached(std::function<void()> fn) {
    if (!pimpl_) return;
    {
        std::lock_guard<std::mutex> lock(pimpl_->queue_mutex);
        pimpl_->tasks.push_back(std::move(fn));
    }
    pimpl_->queue_cv.notify_one();
}

void ThreadPool::shutdown() {
    pimpl_.reset();
}

} // namespace libconveyor
