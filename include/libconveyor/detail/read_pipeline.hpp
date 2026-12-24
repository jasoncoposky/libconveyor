#ifndef LIBCONVEYOR_DETAIL_READ_PIPELINE_HPP
#define LIBCONVEYOR_DETAIL_READ_PIPELINE_HPP

#include "libconveyor/conveyor.h"
#include "libconveyor/detail/ThreadPool.hpp"
#include "libconveyor/detail/buffer_pool.hpp"
#include "libconveyor/detail/kalman_bdp.hpp"
#include "libconveyor/detail/telemetry.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>

namespace libconveyor {

struct ReadSegment {
    std::shared_ptr<char[]> buffer;
    size_t capacity = 0;       // Requested pread size
    off_t file_offset = 0;     // Starting file offset
    size_t valid_bytes = 0;    // Actual bytes returned by pread
    size_t consumed_bytes = 0; // Bytes already consumed or skipped
    uint64_t generation = 0;
    bool ready = false;
    bool is_eof = false;
    bool is_short = false;
    int error_code = 0;

    size_t remaining_bytes() const {
        if (!ready) {
            return (capacity > consumed_bytes) ? (capacity - consumed_bytes) : 0;
        }
        return (valid_bytes > consumed_bytes) ? (valid_bytes - consumed_bytes) : 0;
    }

    off_t end_offset() const {
        return file_offset + static_cast<off_t>(ready ? valid_bytes : capacity);
    }
};

using ReadSegmentPtr = std::shared_ptr<ReadSegment>;

struct ReadPipeline {
    static constexpr size_t kMaxParallelReads = 4;

    storage_handle_t handle = nullptr;
    storage_operations_t ops{};
    std::shared_ptr<ThreadPool> thread_pool;
    Telemetry* telemetry = nullptr;

    size_t initial_capacity = 0;
    size_t max_capacity = 0;
    size_t target_capacity = 0;
    size_t chunk_size = 0;

    std::mutex mutex;
    std::condition_variable cv_consumer;
    std::condition_variable cv_worker_done;
    std::deque<ReadSegmentPtr> queue; // Ordered by file_offset (FIFO)
    size_t queued_bytes = 0;          // Sum of remaining_bytes() across queue
    size_t in_flight_count = 0;
    uint64_t generation = 0;
    bool last_pread_short = false;
    off_t last_read_end_offset = -1;
    size_t sequential_read_hits = 0;
    KalmanBdpController bdp_kf;

    std::atomic<int> active_tasks{0};
    std::atomic<bool> stop_flag{false};
    std::atomic<bool> eof_flag{false};
    std::atomic<off_t> head_in_storage{0};
    std::atomic<bool> stale_flag{false};

    void init(size_t init_cap, size_t max_cap, size_t r_chunk,
              std::shared_ptr<ThreadPool> pool, Telemetry* tel) {
        initial_capacity = init_cap;
        max_capacity = max_cap;
        target_capacity = init_cap;
        chunk_size = r_chunk;
        thread_pool = std::move(pool);
        telemetry = tel;
        if (init_cap > 0 && max_cap > init_cap) {
            bdp_kf.init(init_cap, max_cap);
        }
    }

    bool enabled() const {
        return initial_capacity > 0;
    }

    void stop_and_wait() {
        stop_flag.store(true, std::memory_order_release);
        cv_consumer.notify_all();
        std::unique_lock<std::mutex> lock(mutex);
        cv_worker_done.wait(lock, [this]() {
            return active_tasks.load(std::memory_order_acquire) == 0;
        });
    }

    void recompute_queued_bytes_locked() {
        size_t sum = 0;
        for (const auto& s : queue) {
            sum += s->remaining_bytes();
        }
        queued_bytes = sum;
    }

    void invalidate_locked(off_t new_storage_head) {
        generation++;
        queue.clear();
        queued_bytes = 0;
        in_flight_count = 0;
        eof_flag.store(false, std::memory_order_release);
        last_pread_short = false;
        head_in_storage.store(new_storage_head, std::memory_order_relaxed);
        last_read_end_offset = -1;
        sequential_read_hits = 0;
    }

    bool try_seek_in_window_locked(off_t new_offset) {
        if (queue.empty()) return false;
        const off_t front_off = queue.front()->file_offset + static_cast<off_t>(queue.front()->consumed_bytes);
        const off_t back_end = queue.back()->end_offset();
        if (new_offset < front_off || new_offset > back_end) {
            return false;
        }
        while (!queue.empty()) {
            auto& front = queue.front();
            off_t seg_end = front->end_offset();
            if (new_offset >= seg_end && (front->ready || queue.size() > 1)) {
                queue.pop_front();
                continue;
            }
            if (new_offset > front->file_offset) {
                front->consumed_bytes = static_cast<size_t>(new_offset - front->file_offset);
            }
            break;
        }
        recompute_queued_bytes_locked();
        last_read_end_offset = new_offset;
        if (!eof_flag.load(std::memory_order_relaxed) && !last_pread_short &&
            queued_bytes <= target_capacity / 2) {
            dispatch_locked();
        }
        return true;
    }

    void skip_bytes_locked(size_t n) {
        while (n > 0 && !queue.empty()) {
            auto& front = queue.front();
            size_t avail = front->remaining_bytes();
            if (avail == 0 && front->ready) {
                queue.pop_front();
                continue;
            }
            size_t take = std::min(n, avail);
            front->consumed_bytes += take;
            n -= take;
            if (front->ready && front->consumed_bytes >= front->valid_bytes) {
                queue.pop_front();
            }
        }
        recompute_queued_bytes_locked();
    }

    void maybe_adapt_on_read_locked(off_t read_start_offset, size_t count) {
        if (read_start_offset == last_read_end_offset) {
            sequential_read_hits++;
        } else {
            sequential_read_hits = 0;
        }

        if (max_capacity > target_capacity) {
            if (count > target_capacity ||
                (sequential_read_hits >= 2 && queued_bytes < count && target_capacity < 65536)) {
                size_t new_cap = std::min(max_capacity, std::max(target_capacity * 2, count * 2));
                target_capacity = new_cap;
                chunk_size = std::max(chunk_size, new_cap / 2);
                bdp_kf.current_bucket = target_capacity;
            }
        }
    }

    void dispatch_locked() {
        if (!enabled() || eof_flag.load(std::memory_order_relaxed) ||
            stop_flag.load(std::memory_order_relaxed) || last_pread_short) {
            return;
        }
        const size_t req_size = std::max<size_t>(1, std::min(chunk_size, target_capacity));
        const size_t max_parallel =
            (req_size >= 65536 && target_capacity >= 2 * req_size) ? kMaxParallelReads : 1;

        while (in_flight_count < max_parallel &&
               !eof_flag.load(std::memory_order_relaxed) &&
               !stop_flag.load(std::memory_order_relaxed)) {
            if (!queue.empty() && queued_bytes + req_size > target_capacity) {
                break;
            }
            auto seg = std::make_shared<ReadSegment>();
            size_t align_sz = (req_size >= 4096) ? 4096 : sizeof(void*);
            seg->buffer = BufferPool::instance().acquire_shared(req_size, align_sz);
            if (!seg->buffer) break;

            seg->capacity = req_size;
            seg->file_offset = head_in_storage.load(std::memory_order_relaxed);
            seg->generation = generation;
            head_in_storage.fetch_add(static_cast<off_t>(req_size), std::memory_order_relaxed);

            queue.push_back(seg);
            queued_bytes += req_size;
            in_flight_count++;
            active_tasks.fetch_add(1, std::memory_order_acq_rel);

            thread_pool->submit_detached([this, seg]() {
                this->worker_run(seg);
            });
        }
    }

    void worker_run(const ReadSegmentPtr& seg) {
        ssize_t bytes_read = 0;
        int saved_errno = 0;
        size_t lat_us = 0;
        auto t1 = std::chrono::steady_clock::now();
#ifdef LIBCONVEYOR_USE_TELOS
        StorageOps t_ops{};
        t_ops.pwrite_fn = reinterpret_cast<decltype(StorageOps::pwrite_fn)>(ops.pwrite);
        t_ops.pread_fn = reinterpret_cast<decltype(StorageOps::pread_fn)>(ops.pread);
        t_ops.lseek_fn = reinterpret_cast<decltype(StorageOps::lseek_fn)>(ops.lseek);
        while (true) {
            IoTimedResult ior = conveyor_storage_pread_timed(
                t_ops,
                static_cast<StorageHandle>(handle),
                static_cast<RawBuf>(seg->buffer.get()),
                static_cast<uint64_t>(seg->capacity),
                static_cast<int64_t>(seg->file_offset));
            bytes_read = static_cast<ssize_t>(ior.bytes);
            lat_us = static_cast<size_t>(ior.latency_us);
            if (bytes_read < 0 && errno == EINTR) continue;
            if (bytes_read < 0) saved_errno = errno ? errno : EIO;
            break;
        }
        t1 = std::chrono::steady_clock::now();
#else
        auto t0 = std::chrono::steady_clock::now();
        while (true) {
            bytes_read = ops.pread(handle, seg->buffer.get(), seg->capacity, seg->file_offset);
            if (bytes_read < 0 && errno == EINTR) continue;
            if (bytes_read < 0) saved_errno = errno ? errno : EIO;
            break;
        }
        t1 = std::chrono::steady_clock::now();
        lat_us = static_cast<size_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
#endif

        {
            std::unique_lock<std::mutex> lock(mutex);
            if (seg->generation == generation) {
                if (in_flight_count > 0) in_flight_count--;
                telemetry->record_read_op(bytes_read > 0 ? static_cast<size_t>(bytes_read) : 0, lat_us);

                if (bytes_read > 0) {
                    seg->valid_bytes = static_cast<size_t>(bytes_read);
                    seg->ready = true;

                    if (seg->valid_bytes < seg->capacity) {
                        seg->is_short = true;
                        last_pread_short = true;
                        // Truncate any speculatively queued segments after this short read to avoid gaps
                        auto it = std::find(queue.begin(), queue.end(), seg);
                        if (it != queue.end()) {
                            auto next_it = std::next(it);
                            while (next_it != queue.end()) {
                                if (!(*next_it)->ready && in_flight_count > 0) {
                                    // Mark stale by bumping its generation check via erasure
                                    (*next_it)->generation = ~generation;
                                    in_flight_count--;
                                }
                                next_it = queue.erase(next_it);
                            }
                        }
                        head_in_storage.store(seg->file_offset + static_cast<off_t>(seg->valid_bytes),
                                              std::memory_order_relaxed);
                    } else if (max_capacity > initial_capacity) {
                        size_t new_cap = bdp_kf.observe(
                            seg->valid_bytes, static_cast<double>(lat_us) * 1e-6, t1);
                        if (new_cap > target_capacity) {
                            target_capacity = new_cap;
                            chunk_size = std::max(chunk_size, new_cap / 2);
                        } else if (new_cap > 0 && new_cap < target_capacity &&
                                   new_cap >= initial_capacity) {
                            target_capacity = new_cap;
                            chunk_size = std::clamp(new_cap / 2, initial_capacity, max_capacity);
                        }
                    }
                    recompute_queued_bytes_locked();
                    if (!seg->is_short && queued_bytes <= target_capacity / 2) {
                        dispatch_locked();
                    }
                } else if (bytes_read == 0) {
                    seg->valid_bytes = 0;
                    seg->is_eof = true;
                    seg->ready = true;
                    eof_flag.store(true, std::memory_order_release);
                    auto it = std::find(queue.begin(), queue.end(), seg);
                    if (it != queue.end()) {
                        auto next_it = std::next(it);
                        while (next_it != queue.end()) {
                            if (!(*next_it)->ready && in_flight_count > 0) {
                                (*next_it)->generation = ~generation;
                                in_flight_count--;
                            }
                            next_it = queue.erase(next_it);
                        }
                    }
                    head_in_storage.store(seg->file_offset, std::memory_order_relaxed);
                    recompute_queued_bytes_locked();
                } else {
                    seg->error_code = saved_errno;
                    seg->ready = true;
                    telemetry->set_error(saved_errno);
                }
            }
            lock.unlock();
            cv_consumer.notify_all();
        }

        if (active_tasks.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            std::lock_guard<std::mutex> lock(mutex);
            cv_worker_done.notify_all();
        }
    }

    // Wait until front segment is ready (with data), or EOF / error / stop.
    // Must be called with `mutex` held. Returns true if front has readable bytes.
    bool wait_for_front_data_locked(std::unique_lock<std::mutex>& lock) {
        while (!stop_flag.load(std::memory_order_relaxed)) {
            // Drop any fully-consumed ready segments
            while (!queue.empty() && queue.front()->ready) {
                auto& front = queue.front();
                if (front->error_code != 0) {
                    return false;
                }
                if (front->is_eof) {
                    queue.pop_front();
                    recompute_queued_bytes_locked();
                    return false;
                }
                if (front->consumed_bytes >= front->valid_bytes) {
                    bool was_short = front->is_short;
                    queue.pop_front();
                    recompute_queued_bytes_locked();
                    if (was_short) {
                        last_pread_short = false;
                    }
                    continue;
                }
                return true;
            }

            if (telemetry->last_error() != 0) {
                return false;
            }
            if (queue.empty()) {
                if (eof_flag.load(std::memory_order_acquire)) {
                    return false;
                }
                last_pread_short = false;
                dispatch_locked();
                if (queue.empty()) {
                    return false;
                }
            }

            cv_consumer.wait(lock, [this]() {
                return stop_flag.load(std::memory_order_relaxed) ||
                       telemetry->last_error() != 0 ||
                       (!queue.empty() && queue.front()->ready) ||
                       (queue.empty() && eof_flag.load(std::memory_order_acquire));
            });
        }
        return false;
    }
};

} // namespace libconveyor

#endif // LIBCONVEYOR_DETAIL_READ_PIPELINE_HPP
