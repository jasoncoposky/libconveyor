#include "libconveyor/detail/ThreadPool.hpp"
#include <concurrentqueue.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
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
    moodycamel::ConcurrentQueue<std::function<void()>> tasks;
    std::mutex wait_mutex;
    std::condition_variable wait_cv;
    alignas(64) std::atomic<size_t> pending_tasks{0};
    alignas(64) std::atomic<size_t> sleeping_workers{0};
    std::atomic<bool> stop{false};
    std::vector<std::thread> workers;

    explicit Impl(size_t threads) : num_threads(std::max<size_t>(4, threads)) {
        size_t total_workers = std::max<size_t>(32, num_threads * 2);
        workers.reserve(total_workers);
        for (size_t i = 0; i < total_workers; ++i) {
            workers.emplace_back([this]() {
                std::function<void()> task;
                while (true) {
                    if (tasks.try_dequeue(task)) {
                        pending_tasks.fetch_sub(1, std::memory_order_relaxed);
                        task();
                        task = nullptr;
                        continue;
                    }
                    if (stop.load(std::memory_order_acquire)) {
                        if (tasks.try_dequeue(task)) {
                            pending_tasks.fetch_sub(1, std::memory_order_relaxed);
                            task();
                            task = nullptr;
                            continue;
                        }
                        return;
                    }
                    sleeping_workers.fetch_add(1, std::memory_order_seq_cst);
                    std::unique_lock<std::mutex> lock(wait_mutex);
                    wait_cv.wait(lock, [this]() {
                        return stop.load(std::memory_order_acquire) ||
                               pending_tasks.load(std::memory_order_acquire) > 0;
                    });
                    lock.unlock();
                    sleeping_workers.fetch_sub(1, std::memory_order_relaxed);
                }
            });
        }
    }

    ~Impl() {
        stop.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(wait_mutex);
        }
        wait_cv.notify_all();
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
    struct ParallelCtx {
        const std::function<void(size_t, size_t)>& fn;
        std::atomic<size_t> remaining;
        std::mutex done_mutex;
        std::condition_variable done_cv;
    } ctx{fn, {num_chunks - 1}, {}, {}};

    size_t enqueued = 0;
    for (size_t i = 1; i < num_chunks; ++i) {
        size_t b = first + i * chunk_size;
        size_t e = std::min(last, b + chunk_size);
        if (b >= e) {
            ctx.remaining.fetch_sub(1, std::memory_order_acq_rel);
            continue;
        }
        pimpl_->tasks.enqueue([&ctx, b, e]() {
            ctx.fn(b, e);
            if (ctx.remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> dlock(ctx.done_mutex);
                ctx.done_cv.notify_one();
            }
        });
        pimpl_->pending_tasks.fetch_add(1, std::memory_order_seq_cst);
        ++enqueued;
    }
    if (enqueued > 0 && pimpl_->sleeping_workers.load(std::memory_order_acquire) > 0) {
        std::lock_guard<std::mutex> lock(pimpl_->wait_mutex);
        pimpl_->wait_cv.notify_all();
    }

    // Run chunk 0 inline on caller thread without changing caller CPU affinity
    fn(first, std::min(last, first + chunk_size));

    if (ctx.remaining.load(std::memory_order_acquire) > 0) {
        std::unique_lock<std::mutex> dlock(ctx.done_mutex);
        ctx.done_cv.wait(dlock, [&ctx]() {
            return ctx.remaining.load(std::memory_order_acquire) == 0;
        });
    }
}

void ThreadPool::submit_detached(std::function<void()> fn) {
    if (!pimpl_) return;
    pimpl_->tasks.enqueue(std::move(fn));
    pimpl_->pending_tasks.fetch_add(1, std::memory_order_seq_cst);
    if (pimpl_->sleeping_workers.load(std::memory_order_acquire) > 0) {
        std::lock_guard<std::mutex> lock(pimpl_->wait_mutex);
        pimpl_->wait_cv.notify_one();
    }
}

void ThreadPool::shutdown() {
    pimpl_.reset();
}

} // namespace libconveyor
