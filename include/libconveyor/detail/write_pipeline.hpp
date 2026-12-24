#ifndef LIBCONVEYOR_DETAIL_WRITE_PIPELINE_HPP
#define LIBCONVEYOR_DETAIL_WRITE_PIPELINE_HPP

#include "libconveyor/conveyor.h"
#include "libconveyor/detail/ThreadPool.hpp"
#include "libconveyor/detail/buffer_pool.hpp"
#include "libconveyor/detail/read_pipeline.hpp"
#include "libconveyor/detail/telemetry.hpp"
#include <concurrentqueue.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace libconveyor {

struct Segment : public std::enable_shared_from_this<Segment> {
    // Cache Line 0: Read-mostly metadata
    void* data = nullptr;
    size_t capacity = 0;
    std::atomic<off_t> file_offset{0};
    bool owns_memory = true;
    bool from_pool = true;

    // Cache Line 1: Producer reservation cursor & sealed target
    alignas(64) std::atomic<size_t> reserved_cursor{0};
    std::atomic<size_t> sealed_size{0};

    // Cache Line 2: Completion tracking & lifecycle flags
    alignas(64) std::atomic<size_t> committed_bytes{0};
    std::atomic<uint32_t> active_writers{1};
    std::atomic<bool> is_sealed{false};

    Segment(void* d, size_t cap, bool owns = true, bool pooled = true)
        : data(d),
          capacity(cap),
          file_offset(0),
          owns_memory(owns),
          from_pool(pooled),
          reserved_cursor(0),
          sealed_size(0),
          committed_bytes(0),
          active_writers(1),
          is_sealed(false) {}

    ~Segment() {
        if (data && owns_memory) {
            if (from_pool) {
                BufferPool::instance().release(data, capacity);
            } else {
                std::free(data);
            }
        }
    }

    void reset(off_t offset) {
        file_offset.store(offset, std::memory_order_relaxed);
        reserved_cursor.store(0, std::memory_order_relaxed);
        sealed_size.store(0, std::memory_order_relaxed);
        committed_bytes.store(0, std::memory_order_relaxed);
        active_writers.store(1, std::memory_order_relaxed);
        is_sealed.store(false, std::memory_order_release);
    }
};

using SegmentPtr = std::shared_ptr<Segment>;

struct WriteRequest {
    SegmentPtr segment;
};

struct WritePipeline {
    storage_handle_t handle = nullptr;
    int flags = 0;
    storage_operations_t ops{};
    std::shared_ptr<ThreadPool> thread_pool;
    Telemetry* telemetry = nullptr;
    ReadPipeline* read_pipe = nullptr;

    std::atomic<off_t>* current_file_offset = nullptr;
    std::atomic<off_t>* logical_append_pos = nullptr;
    std::atomic<off_t>* max_written_offset = nullptr;
    std::atomic<uint64_t>* write_epoch = nullptr;

    size_t write_chunk_size = 32 * 1024 * 1024;
    size_t initial_write_capacity = 0;
    size_t max_write_capacity = 0;
    std::atomic<size_t> current_write_capacity{0};

    moodycamel::ConcurrentQueue<SegmentPtr> free_segments;
    moodycamel::ConcurrentQueue<WriteRequest> write_queue;

    std::mutex rotation_mutex;
    std::condition_variable free_segment_cv;
    SegmentPtr active_segment; // Guarded by rotation_mutex
    alignas(64) std::atomic<Segment*> fast_active_seg{nullptr};
    alignas(64) std::atomic<uint32_t> active_fast_writers{0};
    std::deque<SegmentPtr> pending_segments; // Guarded by rotation_mutex (FIFO order for snooping)
    alignas(64) std::atomic<size_t> pending_segments_count{0};

    std::mutex flush_mutex;
    std::condition_variable flush_cv;
    std::mutex idle_mutex;
    std::condition_variable idle_cv;
    std::atomic<bool> stop_flag{false};
    std::atomic<int> active_tasks{0};
    std::atomic<int> pending_requests{0};
    std::atomic<int> unqueued_sealed{0};

    std::unordered_map<void*, SegmentPtr> active_external_segments;
    std::mutex external_segments_mutex;

    void init(size_t init_w_cap,
              size_t max_w_cap,
              size_t w_chunk,
              std::shared_ptr<ThreadPool> pool,
              Telemetry* tel,
              ReadPipeline* rp,
              std::atomic<off_t>* cur_off,
              std::atomic<off_t>* append_pos,
              std::atomic<off_t>* max_off,
              std::atomic<uint64_t>* w_epoch) {
        write_chunk_size = w_chunk;
        initial_write_capacity = init_w_cap;
        max_write_capacity = max_w_cap;
        thread_pool = std::move(pool);
        telemetry = tel;
        read_pipe = rp;
        current_file_offset = cur_off;
        logical_append_pos = append_pos;
        max_written_offset = max_off;
        write_epoch = w_epoch;

        if (init_w_cap > 0 && w_chunk > 0) {
            if (init_w_cap >= 128 * 1024 * 1024 && max_w_cap > init_w_cap && w_chunk >= 1024 * 1024) {
                BufferPool::instance().prewarm(max_w_cap, w_chunk, 4096);
            }
            size_t num_segments = std::min<size_t>(256, std::max<size_t>(1, init_w_cap / w_chunk));
            for (size_t i = 0; i < num_segments; ++i) {
                allocate_and_enqueue_segment();
            }
        }
    }

    void stop_and_wait() {
        stop_flag.store(true, std::memory_order_release);
        free_segment_cv.notify_all();
        idle_cv.notify_all();

        std::unique_lock<std::mutex> lock(flush_mutex);
        flush_cv.wait(lock, [this]() {
            return active_tasks.load(std::memory_order_acquire) == 0;
        });
    }

    bool allocate_and_enqueue_segment() {
        size_t cur = current_write_capacity.load(std::memory_order_relaxed);
        while (true) {
            if (max_write_capacity > 0 && cur >= max_write_capacity) {
                return false;
            }
            if (current_write_capacity.compare_exchange_weak(
                    cur, cur + write_chunk_size, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                break;
            }
        }

        size_t align_sz = (write_chunk_size >= 4096) ? 4096 : sizeof(void*);
        if (align_sz < sizeof(void*)) align_sz = sizeof(void*);
        void* raw_ptr = BufferPool::instance().acquire(write_chunk_size, align_sz);
        if (raw_ptr != nullptr) {
            free_segments.enqueue(std::make_shared<Segment>(raw_ptr, write_chunk_size, true, true));
            return true;
        }
        current_write_capacity.fetch_sub(write_chunk_size, std::memory_order_relaxed);
        return false;
    }

    void enqueue_sealed_segment(const SegmentPtr& seg) {
        pending_requests.fetch_add(1, std::memory_order_acq_rel);
        write_queue.enqueue({seg});
        unqueued_sealed.fetch_sub(1, std::memory_order_acq_rel);
        idle_cv.notify_all();
        trigger_worker();
    }

    // Must be called with rotation_mutex held
    void seal_active_segment_locked() {
        SegmentPtr seg = active_segment;
        if (!seg) return;

        fast_active_seg.store(nullptr, std::memory_order_seq_cst);
        while (active_fast_writers.load(std::memory_order_acquire) > 0) {
            std::this_thread::yield();
        }

        size_t actual_reserved = seg->reserved_cursor.exchange(seg->capacity, std::memory_order_acq_rel);
        if (actual_reserved > seg->capacity) {
            actual_reserved = seg->capacity;
        }
        active_segment.reset();

        if (actual_reserved == 0) {
            auto it = std::find(pending_segments.begin(), pending_segments.end(), seg);
            if (it != pending_segments.end()) {
                pending_segments.erase(it);
                pending_segments_count.fetch_sub(1, std::memory_order_release);
            }
            seg->reset(0);
            free_segments.enqueue(seg);
            free_segment_cv.notify_one();
            return;
        }

        unqueued_sealed.fetch_add(1, std::memory_order_acq_rel);
        seg->sealed_size.store(actual_reserved, std::memory_order_relaxed);
        seg->is_sealed.store(true, std::memory_order_release);

        off_t seg_end = seg->file_offset.load(std::memory_order_relaxed) + static_cast<off_t>(actual_reserved);
        off_t prev_max = max_written_offset->load(std::memory_order_relaxed);
        while (seg_end > prev_max &&
               !max_written_offset->compare_exchange_weak(prev_max, seg_end, std::memory_order_relaxed)) {
        }

        if (seg->active_writers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            enqueue_sealed_segment(seg);
        }
    }

    void trigger_worker(bool allow_active = false) {
        int pending = pending_requests.load(std::memory_order_acquire);
        if (!allow_active && pending == 0) return;
        if (stop_flag.load(std::memory_order_acquire)) return;
        int limit = (write_chunk_size >= 1024 * 1024 && !(flags & O_APPEND)) ? 16 : 1;
        int max_tasks = allow_active ? std::max(1, std::min(pending, limit)) : std::min(pending, limit);
        int cur_tasks = active_tasks.load(std::memory_order_relaxed);
        while (cur_tasks < max_tasks) {
            if (active_tasks.compare_exchange_weak(
                    cur_tasks, cur_tasks + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                thread_pool->submit_detached([this]() {
                    this->worker_run();
                });
                return;
            }
        }
    }

    void worker_run() {
        while (true) {
            WriteRequest req;
            if (!write_queue.try_dequeue(req)) {
                if (stop_flag.load(std::memory_order_acquire) ||
                    active_tasks.load(std::memory_order_relaxed) > 1) {
                    break;
                }
                Segment* cur_fast = fast_active_seg.load(std::memory_order_acquire);
                if (cur_fast != nullptr) {
                    size_t last_cursor = cur_fast->reserved_cursor.load(std::memory_order_relaxed);
                    bool interrupted = false;
                    int idle_ticks = 0;
                    while (idle_ticks < 5) {
                        {
                            std::unique_lock<std::mutex> ilock(idle_mutex);
                            idle_cv.wait_for(ilock, std::chrono::milliseconds(2), [this]() {
                                return stop_flag.load(std::memory_order_acquire) ||
                                       pending_requests.load(std::memory_order_acquire) > 0;
                            });
                        }
                        if (stop_flag.load(std::memory_order_acquire) ||
                            pending_requests.load(std::memory_order_acquire) > 0) {
                            interrupted = true;
                            break;
                        }
                        Segment* now_fast = fast_active_seg.load(std::memory_order_acquire);
                        if (now_fast == nullptr) {
                            interrupted = true;
                            break;
                        }
                        size_t now_cursor = now_fast->reserved_cursor.load(std::memory_order_relaxed);
                        if (now_fast != cur_fast || now_cursor != last_cursor) {
                            cur_fast = now_fast;
                            last_cursor = now_cursor;
                            idle_ticks = 0;
                        } else {
                            idle_ticks++;
                        }
                    }
                    if (!interrupted && !stop_flag.load(std::memory_order_acquire)) {
                        std::lock_guard<std::mutex> lock(rotation_mutex);
                        if (active_segment && active_segment.get() == cur_fast &&
                            active_segment->reserved_cursor.load(std::memory_order_relaxed) > 0) {
                            seal_active_segment_locked();
                        }
                    }
                    if (pending_requests.load(std::memory_order_acquire) > 0) {
                        continue;
                    }
                }
                break;
            }

            SegmentPtr seg = req.segment;
            if (seg && seg->data) {
                size_t bytes_to_write = seg->sealed_size.load(std::memory_order_acquire);
                size_t bytes_written = 0;
                bool error_occurred = false;
                off_t base_offset = seg->file_offset.load(std::memory_order_relaxed);

                size_t total_lat_us = 0;
#ifdef LIBCONVEYOR_USE_TELOS
                StorageOps t_ops{};
                t_ops.pwrite_fn = reinterpret_cast<decltype(StorageOps::pwrite_fn)>(ops.pwrite);
                t_ops.pread_fn = reinterpret_cast<decltype(StorageOps::pread_fn)>(ops.pread);
                t_ops.lseek_fn = reinterpret_cast<decltype(StorageOps::lseek_fn)>(ops.lseek);
                while (bytes_written < bytes_to_write) {
                    IoTimedResult ior = conveyor_storage_pwrite_timed(
                        t_ops,
                        static_cast<StorageHandle>(handle),
                        const_cast<void*>(static_cast<const void*>(
                            static_cast<const char*>(seg->data) + bytes_written)),
                        static_cast<uint64_t>(bytes_to_write - bytes_written),
                        static_cast<int64_t>(base_offset + static_cast<off_t>(bytes_written)));
                    total_lat_us += static_cast<size_t>(ior.latency_us);
                    if (ior.bytes > 0) {
                        bytes_written += static_cast<size_t>(ior.bytes);
                    } else if (ior.bytes == 0) {
                        telemetry->set_error(EIO);
                        error_occurred = true;
                        break;
                    } else {
                        if (errno == EINTR) continue;
                        telemetry->set_error(errno);
                        error_occurred = true;
                        break;
                    }
                }
                telemetry->record_write_op(bytes_written, total_lat_us, !error_occurred);
#else
                auto t0 = std::chrono::steady_clock::now();
                while (bytes_written < bytes_to_write) {
                    ssize_t ret = ops.pwrite(handle,
                                             static_cast<const char*>(seg->data) + bytes_written,
                                             bytes_to_write - bytes_written,
                                             base_offset + static_cast<off_t>(bytes_written));
                    if (ret > 0) {
                        bytes_written += static_cast<size_t>(ret);
                    } else if (ret == 0) {
                        telemetry->set_error(EIO);
                        error_occurred = true;
                        break;
                    } else {
                        if (errno == EINTR) continue;
                        telemetry->set_error(errno);
                        error_occurred = true;
                        break;
                    }
                }
                auto t1 = std::chrono::steady_clock::now();
                total_lat_us = static_cast<size_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
                telemetry->record_write_op(bytes_written, total_lat_us, !error_occurred);
#endif

                if (!error_occurred && read_pipe) {
                    off_t write_end = base_offset + static_cast<off_t>(bytes_written);
                    off_t storage_head = read_pipe->head_in_storage.load(std::memory_order_relaxed);
                    if (write_end > storage_head) {
                        read_pipe->eof_flag.store(false, std::memory_order_release);
                        read_pipe->cv_consumer.notify_all();
                    }
                    if (read_pipe->enabled() && base_offset < storage_head) {
                        read_pipe->stale_flag.store(true, std::memory_order_release);
                    }
                }

                {
                    std::lock_guard<std::mutex> lock(rotation_mutex);
                    write_epoch->fetch_add(1, std::memory_order_release);
                    auto it = std::find(pending_segments.begin(), pending_segments.end(), seg);
                    if (it != pending_segments.end()) {
                        pending_segments.erase(it);
                        pending_segments_count.fetch_sub(1, std::memory_order_release);
                    }
                }

                if (seg->from_pool) {
                    seg->reset(0);
                    free_segments.enqueue(seg);
                    free_segment_cv.notify_one();
                }
            }

            if (pending_requests.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> flock(flush_mutex);
                flush_cv.notify_all();
            }
        }

        int remaining_tasks = active_tasks.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (remaining_tasks == 0) {
            if ((pending_requests.load(std::memory_order_acquire) > 0 ||
                 fast_active_seg.load(std::memory_order_acquire) != nullptr) &&
                !stop_flag.load(std::memory_order_acquire)) {
                trigger_worker(true);
            } else {
                std::lock_guard<std::mutex> flock(flush_mutex);
                flush_cv.notify_all();
            }
        }
    }
};

} // namespace libconveyor

#endif // LIBCONVEYOR_DETAIL_WRITE_PIPELINE_HPP
