#include "libconveyor/conveyor.h"
#include "libconveyor/detail/buffer_pool.hpp"
#include "libconveyor/detail/kalman_bdp.hpp"
#include "libconveyor/detail/ring_buffer.h"
#include "libconveyor/detail/ThreadPool.hpp"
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
#include <vector>

#if defined(__linux__)
#include <sys/mman.h>
#endif

#ifndef O_ACCMODE
#define O_ACCMODE (O_RDONLY | O_WRONLY | O_RDWR)
#endif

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

struct ReadViewPin {
    std::shared_ptr<char[]> ring_buf;
    SegmentPtr write_seg;
    size_t max_size = 0;
};

struct ConveyorImpl {
    storage_handle_t handle = nullptr;
    int flags = 0;
    storage_operations_t ops{};
    size_t write_chunk_size = 32 * 1024 * 1024;
    size_t read_chunk_size = 32 * 1024 * 1024;
    size_t initial_write_capacity = 0;
    size_t max_write_capacity = 0;
    size_t initial_read_capacity = 0;
    size_t max_read_capacity = 0;
    KalmanBdpController read_bdp_kf;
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
    std::atomic<bool> write_worker_stop_flag{false};
    std::atomic<int> active_write_tasks{0};
    std::atomic<int> pending_write_requests{0};
    std::atomic<int> unqueued_sealed_segments{0};

    alignas(64) std::atomic<off_t> current_file_offset{0};
    alignas(64) std::atomic<off_t> current_read_offset{0};
    std::atomic<bool> read_buffer_stale{false};
    alignas(64) std::atomic<off_t> logical_append_pos{0};
    std::atomic<off_t> max_written_offset{0};
    alignas(64) std::atomic<uint64_t> write_epoch{0};
    std::atomic<uint64_t> read_buffer_write_epoch{0};

    std::shared_ptr<ThreadPool> thread_pool;

    RingBuffer read_buffer;
    std::mutex read_mutex;
    std::condition_variable read_cv_consumer;
    std::condition_variable read_cv_worker_done;
    std::atomic<bool> read_task_running{false};
    std::atomic<int> active_read_tasks{0};
    std::atomic<bool> read_worker_stop_flag{false};
    std::atomic<bool> read_eof_flag{false};
    std::atomic<off_t> read_head_in_storage{0};
    uint64_t read_generation = 0; // Guarded by read_mutex
    bool pread_in_flight = false; // Guarded by read_mutex
    size_t pread_in_flight_bytes = 0; // Guarded by read_mutex
    size_t pending_skip_bytes = 0; // Guarded by read_mutex
    bool last_pread_short = false; // Guarded by read_mutex
    off_t last_read_end_offset = -1; // Guarded by read_mutex
    size_t sequential_read_hits = 0; // Guarded by read_mutex
    size_t pinned_read_views = 0;    // Guarded by read_mutex

    std::unordered_map<void*, SegmentPtr> active_external_segments;
    std::mutex external_segments_mutex;

    struct {
        std::atomic<size_t> bytes_written{0};
        std::atomic<size_t> bytes_read{0};
        std::atomic<size_t> write_latency_us_sum{0};
        std::atomic<size_t> write_ops_count{0};
        std::atomic<size_t> read_latency_us_sum{0};
        std::atomic<size_t> read_ops_count{0};
        std::atomic<size_t> write_buffer_full_events{0};
        std::atomic<int> last_error_code{0};
    } stats;

    ConveyorImpl(size_t init_w_cap,
                 size_t max_w_cap,
                 size_t init_r_cap,
                 size_t max_r_cap,
                 size_t w_chunk,
                 size_t r_chunk)
        : write_chunk_size(w_chunk),
          read_chunk_size(r_chunk),
          initial_write_capacity(init_w_cap),
          max_write_capacity(max_w_cap),
          initial_read_capacity(init_r_cap),
          max_read_capacity(max_r_cap),
          read_buffer(init_r_cap ? init_r_cap : 1) {
        thread_pool = ThreadPool::get_shared_instance();
        if (init_r_cap > 0 && max_r_cap > init_r_cap) {
            read_bdp_kf.init(init_r_cap, max_r_cap);
        }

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

    ~ConveyorImpl() {
        stop_workers();
    }

    void stop_workers() {
        write_worker_stop_flag.store(true, std::memory_order_release);
        read_worker_stop_flag.store(true, std::memory_order_release);
        free_segment_cv.notify_all();
        idle_cv.notify_all();
        read_cv_consumer.notify_all();

        {
            std::unique_lock<std::mutex> lock(flush_mutex);
            flush_cv.wait(lock, [this]() {
                return active_write_tasks.load(std::memory_order_acquire) == 0;
            });
        }
        {
            std::unique_lock<std::mutex> lock(read_mutex);
            read_cv_worker_done.wait(lock, [this]() {
                return active_read_tasks.load(std::memory_order_acquire) == 0;
            });
        }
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
        pending_write_requests.fetch_add(1, std::memory_order_acq_rel);
        write_queue.enqueue({seg});
        unqueued_sealed_segments.fetch_sub(1, std::memory_order_acq_rel);
        idle_cv.notify_all();
        triggerWriteTask();
    }

    // Must be called with rotation_mutex held
    void seal_active_segment_locked() {
        SegmentPtr seg = active_segment;
        if (!seg) return;

        fast_active_seg.store(nullptr, std::memory_order_seq_cst);
        // Wait for any thread currently inside the lock-free reservation window
        while (active_fast_writers.load(std::memory_order_acquire) > 0) {
            std::this_thread::yield();
        }

        size_t actual_reserved = seg->reserved_cursor.exchange(seg->capacity, std::memory_order_acq_rel);
        if (actual_reserved > seg->capacity) {
            actual_reserved = seg->capacity;
        }
        active_segment.reset();

        if (actual_reserved == 0) {
            // Segment was never written to; remove from pending_segments and return to pool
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

        unqueued_sealed_segments.fetch_add(1, std::memory_order_acq_rel);
        seg->sealed_size.store(actual_reserved, std::memory_order_relaxed);
        seg->is_sealed.store(true, std::memory_order_release);

        off_t seg_end = seg->file_offset.load(std::memory_order_relaxed) + static_cast<off_t>(actual_reserved);
        off_t prev_max = max_written_offset.load(std::memory_order_relaxed);
        while (seg_end > prev_max &&
               !max_written_offset.compare_exchange_weak(prev_max, seg_end, std::memory_order_relaxed)) {
        }

        if (seg->active_writers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            enqueue_sealed_segment(seg);
        }
    }

    void triggerWriteTask(bool allow_active = false) {
        int pending = pending_write_requests.load(std::memory_order_acquire);
        if (!allow_active && pending == 0) return;
        if (write_worker_stop_flag.load(std::memory_order_acquire)) return;
        int limit = (write_chunk_size >= 1024 * 1024 && !(flags & O_APPEND)) ? 16 : 1;
        int max_tasks = allow_active ? std::max(1, std::min(pending, limit)) : std::min(pending, limit);
        int cur_tasks = active_write_tasks.load(std::memory_order_relaxed);
        while (cur_tasks < max_tasks) {
            if (active_write_tasks.compare_exchange_weak(
                    cur_tasks, cur_tasks + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                thread_pool->submit_detached([this]() {
                    this->writeWorkerTask();
                });
                return;
            }
        }
    }

    void writeWorkerTask() {
        while (true) {
            WriteRequest req;
            if (!write_queue.try_dequeue(req)) {
                if (write_worker_stop_flag.load(std::memory_order_acquire) ||
                    active_write_tasks.load(std::memory_order_relaxed) > 1) {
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
                                return write_worker_stop_flag.load(std::memory_order_acquire) ||
                                       pending_write_requests.load(std::memory_order_acquire) > 0;
                            });
                        }
                        if (write_worker_stop_flag.load(std::memory_order_acquire) ||
                            pending_write_requests.load(std::memory_order_acquire) > 0) {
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
                    if (!interrupted && !write_worker_stop_flag.load(std::memory_order_acquire)) {
                        std::lock_guard<std::mutex> lock(rotation_mutex);
                        if (active_segment && active_segment.get() == cur_fast &&
                            active_segment->reserved_cursor.load(std::memory_order_relaxed) > 0) {
                            seal_active_segment_locked();
                        }
                    }
                    if (pending_write_requests.load(std::memory_order_acquire) > 0) {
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

                auto t0 = std::chrono::steady_clock::now();
                while (bytes_written < bytes_to_write) {
                    ssize_t ret = ops.pwrite(handle,
                                             static_cast<const char*>(seg->data) + bytes_written,
                                             bytes_to_write - bytes_written,
                                             base_offset + static_cast<off_t>(bytes_written));
                    if (ret > 0) {
                        bytes_written += static_cast<size_t>(ret);
                    } else if (ret == 0) {
                        stats.last_error_code.store(EIO, std::memory_order_release);
                        error_occurred = true;
                        break;
                    } else {
                        if (errno == EINTR) continue;
                        stats.last_error_code.store(errno ? errno : EIO, std::memory_order_release);
                        error_occurred = true;
                        break;
                    }
                }
                auto t1 = std::chrono::steady_clock::now();
                auto lat_us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
                stats.write_latency_us_sum.fetch_add(static_cast<size_t>(lat_us), std::memory_order_relaxed);
                stats.write_ops_count.fetch_add(1, std::memory_order_relaxed);

                if (!error_occurred) {
                    stats.bytes_written.fetch_add(bytes_written, std::memory_order_relaxed);
                    off_t write_end = base_offset + static_cast<off_t>(bytes_written);
                    off_t storage_head = read_head_in_storage.load(std::memory_order_relaxed);
                    if (write_end > storage_head) {
                        read_eof_flag.store(false, std::memory_order_release);
                        read_cv_consumer.notify_all();
                    }
                    // Mark read_buffer potentially stale if this flushed write overlaps prefetched range
                    if (read_buffer.capacity > 1 && base_offset < storage_head) {
                        read_buffer_stale.store(true, std::memory_order_release);
                    }
                }

                // Remove from pending_segments and recycle to free_segments
                {
                    std::lock_guard<std::mutex> lock(rotation_mutex);
                    write_epoch.fetch_add(1, std::memory_order_release);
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

            if (pending_write_requests.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> flock(flush_mutex);
                flush_cv.notify_all();
            }
        }

        int remaining_tasks = active_write_tasks.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (remaining_tasks == 0) {
            if ((pending_write_requests.load(std::memory_order_acquire) > 0 ||
                 fast_active_seg.load(std::memory_order_acquire) != nullptr) &&
                !write_worker_stop_flag.load(std::memory_order_acquire)) {
                triggerWriteTask(true);
            } else {
                std::lock_guard<std::mutex> flock(flush_mutex);
                flush_cv.notify_all();
            }
        }
    }

    void triggerReadTaskLocked() {
        if (read_buffer.capacity <= 1 || read_eof_flag.load(std::memory_order_relaxed) ||
            read_worker_stop_flag.load(std::memory_order_relaxed)) {
            return;
        }
        if (!read_task_running.exchange(true, std::memory_order_acq_rel)) {
            active_read_tasks.fetch_add(1, std::memory_order_acq_rel);
            thread_pool->submit_detached([this]() {
                this->readWorkerTask();
            });
        }
    }

    void readWorkerTask() {
        while (true) {
            std::shared_ptr<char[]> buf_ref;
            size_t write_idx = 0;
            size_t n = 0;
            off_t read_pos = 0;
            uint64_t gen = 0;

            {
                std::unique_lock<std::mutex> lock(read_mutex);
                if (read_buffer.capacity <= 1 ||
                    read_buffer.available_space() == 0 ||
                    read_eof_flag.load(std::memory_order_relaxed) ||
                    read_worker_stop_flag.load(std::memory_order_relaxed)) {
                    read_task_running.store(false, std::memory_order_release);
                    break;
                }
                buf_ref = read_buffer.buffer;
                write_idx = read_buffer.head;
                n = std::min(read_chunk_size, read_buffer.contiguous_writable_bytes());
                read_pos = read_head_in_storage.load(std::memory_order_relaxed);
                gen = read_generation;
                pread_in_flight = true;
                pread_in_flight_bytes = n;
            }

            auto t0 = std::chrono::steady_clock::now();
            ssize_t bytes_read = ops.pread(handle, buf_ref.get() + write_idx, n, read_pos);
            auto t1 = std::chrono::steady_clock::now();
            auto lat_us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();

            {
                std::unique_lock<std::mutex> lock(read_mutex);
                pread_in_flight = false;
                pread_in_flight_bytes = 0;
                if (gen != read_generation) {
                    // Buffer was invalidated by lseek or resized while pread was in flight
                    if (read_worker_stop_flag.load(std::memory_order_relaxed)) {
                        read_task_running.store(false, std::memory_order_release);
                        break;
                    }
                    continue;
                }

                stats.read_latency_us_sum.fetch_add(static_cast<size_t>(lat_us), std::memory_order_relaxed);
                stats.read_ops_count.fetch_add(1, std::memory_order_relaxed);

                if (bytes_read > 0) {
                    read_buffer.commit_write(static_cast<size_t>(bytes_read));
                    read_head_in_storage.fetch_add(static_cast<off_t>(bytes_read), std::memory_order_relaxed);
                    stats.bytes_read.fetch_add(static_cast<size_t>(bytes_read), std::memory_order_relaxed);
                    if (pending_skip_bytes > 0) {
                        size_t skipped = read_buffer.read(nullptr, pending_skip_bytes);
                        pending_skip_bytes -= skipped;
                        if (pending_skip_bytes > 0) {
                            off_t target = read_head_in_storage.load(std::memory_order_relaxed) +
                                           static_cast<off_t>(pending_skip_bytes);
                            pending_skip_bytes = 0;
                            read_buffer.clear();
                            read_head_in_storage.store(target, std::memory_order_relaxed);
                            last_pread_short = false;
                            lock.unlock();
                            read_cv_consumer.notify_all();
                            continue;
                        }
                    }
                    if (static_cast<size_t>(bytes_read) < n && !read_buffer.empty()) {
                        last_pread_short = true;
                        read_task_running.store(false, std::memory_order_release);
                        lock.unlock();
                        read_cv_consumer.notify_all();
                        break;
                    }
                    last_pread_short = false;
                    if (max_read_capacity > initial_read_capacity && pinned_read_views == 0) {
                        size_t new_cap = read_bdp_kf.observe(
                            static_cast<size_t>(bytes_read), static_cast<double>(lat_us) * 1e-6, t1);
                        if (new_cap > read_buffer.capacity) {
                            read_buffer.resize(new_cap);
                            read_chunk_size = std::max(read_chunk_size, new_cap);
                        } else if (new_cap > 0 && new_cap < read_buffer.capacity &&
                                   new_cap >= read_buffer.available_data() &&
                                   new_cap >= initial_read_capacity) {
                            read_buffer.shrink(new_cap);
                            read_chunk_size = std::clamp(new_cap, initial_read_capacity, max_read_capacity);
                        }
                    }
                } else if (bytes_read == 0) {
                    if (pending_skip_bytes > 0) {
                        read_head_in_storage.fetch_add(static_cast<off_t>(pending_skip_bytes),
                                                       std::memory_order_relaxed);
                        pending_skip_bytes = 0;
                    }
                    read_eof_flag.store(true, std::memory_order_release);
                    read_task_running.store(false, std::memory_order_release);
                    lock.unlock();
                    read_cv_consumer.notify_all();
                    break;
                } else {
                    if (errno == EINTR) continue;
                    if (pending_skip_bytes > 0) {
                        read_head_in_storage.fetch_add(static_cast<off_t>(pending_skip_bytes),
                                                       std::memory_order_relaxed);
                        pending_skip_bytes = 0;
                    }
                    stats.last_error_code.store(errno ? errno : EIO, std::memory_order_release);
                    read_task_running.store(false, std::memory_order_release);
                    lock.unlock();
                    read_cv_consumer.notify_all();
                    break;
                }
                lock.unlock();
                read_cv_consumer.notify_all();
            }
        }

        if (active_read_tasks.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            std::lock_guard<std::mutex> lock(read_mutex);
            read_cv_worker_done.notify_all();
        }
    }
};

} // namespace libconveyor

using namespace libconveyor;

extern "C" {

conveyor_t* conveyor_create(const conveyor_config_t* cfg) {
    if (!cfg) return nullptr;

    size_t init_w = cfg->initial_write_size;
    size_t max_w = (cfg->max_write_size >= init_w) ? cfg->max_write_size : init_w;
    size_t init_r = cfg->initial_read_size;
    size_t max_r = (cfg->max_read_size >= init_r) ? cfg->max_read_size : init_r;
    if (init_r >= 1024 * 1024 && max_r > init_r) {
        init_r = std::min<size_t>(max_r, 16 * 1024 * 1024);
    }

    size_t default_w_chunk = 32 * 1024 * 1024;
    if (init_w > 0 && init_w < default_w_chunk) {
        default_w_chunk = (init_w >= 65536) ? (init_w / 4) : init_w;
    }
    size_t w_chunk = (cfg->write_chunk_size > 0) ? cfg->write_chunk_size : default_w_chunk;
    if (max_w > 0 && w_chunk > max_w) {
        w_chunk = max_w;
    }

    size_t default_r_chunk = 32 * 1024 * 1024;
    if (init_r > 0 && init_r < default_r_chunk) {
        default_r_chunk = init_r;
    }
    size_t r_chunk = (cfg->read_chunk_size > 0) ? cfg->read_chunk_size : default_r_chunk;

    auto* impl = new ConveyorImpl(init_w, max_w, init_r, max_r, w_chunk, r_chunk);
    impl->handle = cfg->handle;
    impl->flags = cfg->flags;
    impl->ops = cfg->ops;

    if (impl->ops.lseek) {
        if (impl->flags & O_APPEND) {
            off_t end_pos = impl->ops.lseek(impl->handle, 0, SEEK_END);
            if (end_pos < 0) end_pos = 0;
            impl->logical_append_pos.store(end_pos, std::memory_order_relaxed);
            impl->current_file_offset.store(end_pos, std::memory_order_relaxed);
            impl->max_written_offset.store(end_pos, std::memory_order_relaxed);
        } else {
            off_t cur_pos = impl->ops.lseek(impl->handle, 0, SEEK_CUR);
            if (cur_pos < 0) cur_pos = 0;
            impl->current_file_offset.store(cur_pos, std::memory_order_relaxed);
            impl->max_written_offset.store(cur_pos, std::memory_order_relaxed);
        }
    }
    impl->current_read_offset.store(impl->current_file_offset.load(std::memory_order_relaxed),
                                    std::memory_order_relaxed);
    impl->read_head_in_storage.store(impl->current_file_offset.load(std::memory_order_relaxed),
                                     std::memory_order_relaxed);

    // Proactive read-ahead if opened in read-only mode or with read-intent buffer sizing
    if (init_r > 0 && ((impl->flags & O_ACCMODE) == O_RDONLY ||
                       (impl->handle != nullptr && (impl->flags & O_ACCMODE) == O_RDWR &&
                        init_r > init_w && !(impl->flags & (O_CREAT | O_TRUNC))))) {
        std::lock_guard<std::mutex> lock(impl->read_mutex);
        impl->triggerReadTaskLocked();
    }

    return reinterpret_cast<conveyor_t*>(impl);
}

void conveyor_destroy(conveyor_t* conv) {
    if (!conv) return;
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    conveyor_flush(conv);
    impl->stop_workers();
    delete impl;
}

void conveyor_stop(conveyor_t* conv) {
    if (!conv) return;
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    impl->stop_workers();
}

ssize_t conveyor_write(conveyor_t* conv, const void* buf, size_t count) {
    if (!conv) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    if ((impl->flags & O_ACCMODE) == O_RDONLY) {
        errno = EBADF;
        return LIBCONVEYOR_ERROR;
    }
    int sticky_err = impl->stats.last_error_code.load(std::memory_order_acquire);
    if (sticky_err != 0) {
        errno = sticky_err;
        return LIBCONVEYOR_ERROR;
    }
    if (!buf || count == 0) return 0;

    size_t max_allowed = std::max(impl->write_chunk_size, impl->max_write_capacity);
    if (count > max_allowed) {
        errno = EMSGSIZE;
        return LIBCONVEYOR_ERROR;
    }

    impl->write_epoch.fetch_add(1, std::memory_order_release);
    const char* in_ptr = static_cast<const char*>(buf);
    size_t total_written = 0;

    while (total_written < count) {
        sticky_err = impl->stats.last_error_code.load(std::memory_order_acquire);
        if (sticky_err != 0) {
            errno = sticky_err;
            return LIBCONVEYOR_ERROR;
        }

        size_t remaining = count - total_written;
        Segment* raw_seg = nullptr;
        size_t offset_in_seg = 0;
        size_t reservation = 0;

        // 1. Lock-free fast path reservation
        if (impl->fast_active_seg.load(std::memory_order_relaxed) != nullptr) {
            impl->active_fast_writers.fetch_add(1, std::memory_order_seq_cst);
            raw_seg = impl->fast_active_seg.load(std::memory_order_acquire);
            if (raw_seg && !raw_seg->is_sealed.load(std::memory_order_relaxed) &&
                raw_seg->reserved_cursor.load(std::memory_order_relaxed) < raw_seg->capacity) {
                size_t cur = raw_seg->reserved_cursor.fetch_add(remaining, std::memory_order_acq_rel);
                if (cur < raw_seg->capacity) {
                    reservation = std::min(remaining, raw_seg->capacity - cur);
                    raw_seg->active_writers.fetch_add(1, std::memory_order_relaxed);
                    offset_in_seg = cur;
                    impl->current_file_offset.fetch_add(static_cast<off_t>(reservation), std::memory_order_relaxed);
                    if (impl->flags & O_APPEND) {
                        impl->logical_append_pos.fetch_add(static_cast<off_t>(reservation), std::memory_order_relaxed);
                    }
                    if (offset_in_seg + reservation == raw_seg->capacity) {
                        Segment* expected_seg = raw_seg;
                        impl->fast_active_seg.compare_exchange_strong(
                            expected_seg, nullptr, std::memory_order_release, std::memory_order_relaxed);
                    }
                }
            }
            impl->active_fast_writers.fetch_sub(1, std::memory_order_release);
        }

        // 2. Slow path: segment rotation / allocation / backpressure wait
        if (reservation == 0) {
            std::unique_lock<std::mutex> lock(impl->rotation_mutex);
            SegmentPtr seg = impl->active_segment;
            if (seg && !seg->is_sealed.load(std::memory_order_relaxed) &&
                seg->reserved_cursor.load(std::memory_order_relaxed) < seg->capacity) {
                // Another thread already rotated in a fresh segment
                continue;
            }

            if (seg) {
                impl->seal_active_segment_locked();
            }

            SegmentPtr next_seg;
            while (!impl->free_segments.try_dequeue(next_seg)) {
                if (impl->allocate_and_enqueue_segment()) {
                    continue;
                }
                impl->stats.write_buffer_full_events.fetch_add(1, std::memory_order_relaxed);
                impl->triggerWriteTask();

                auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                bool got_segment = impl->free_segment_cv.wait_until(lock, deadline, [&]() {
                    return impl->write_worker_stop_flag.load(std::memory_order_relaxed) ||
                           impl->stats.last_error_code.load(std::memory_order_relaxed) != 0 ||
                           impl->free_segments.try_dequeue(next_seg);
                });

                if (impl->stats.last_error_code.load(std::memory_order_relaxed) != 0) {
                    errno = impl->stats.last_error_code.load(std::memory_order_relaxed);
                    return LIBCONVEYOR_ERROR;
                }
                if (impl->write_worker_stop_flag.load(std::memory_order_relaxed)) {
                    errno = ESHUTDOWN;
                    return LIBCONVEYOR_ERROR;
                }
                if (!got_segment || !next_seg) {
                    errno = ETIMEDOUT;
                    return LIBCONVEYOR_ERROR;
                }
                break;
            }

            off_t start_off = (impl->flags & O_APPEND)
                                  ? impl->logical_append_pos.load(std::memory_order_relaxed)
                                  : impl->current_file_offset.load(std::memory_order_relaxed);
            next_seg->reset(start_off);
            impl->pending_segments.push_back(next_seg);
            impl->pending_segments_count.fetch_add(1, std::memory_order_release);
            impl->active_segment = next_seg;
            impl->fast_active_seg.store(next_seg.get(), std::memory_order_seq_cst);
            continue;
        }

        // 3. Perform memory copy completely outside of rotation_mutex
        std::memcpy(static_cast<char*>(raw_seg->data) + offset_in_seg, in_ptr + total_written, reservation);
        total_written += reservation;

        // 4. Commit bytes and release writer reference; enqueue if last reference after seal
        raw_seg->committed_bytes.fetch_add(reservation, std::memory_order_release);
        if (offset_in_seg + reservation == raw_seg->capacity) {
            std::lock_guard<std::mutex> lock(impl->rotation_mutex);
            if (impl->active_segment.get() == raw_seg) {
                impl->seal_active_segment_locked();
            }
        }

        if (raw_seg->active_writers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            impl->enqueue_sealed_segment(raw_seg->shared_from_this());
        } else if (offset_in_seg == 0) {
            impl->triggerWriteTask(true);
        }
    }

    return static_cast<ssize_t>(total_written);
}

ssize_t conveyor_read(conveyor_t* conv, void* buf, size_t count) {
    if (!conv) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    if ((impl->flags & O_ACCMODE) == O_WRONLY) {
        errno = EBADF;
        return LIBCONVEYOR_ERROR;
    }
    int sticky_err = impl->stats.last_error_code.load(std::memory_order_acquire);
    if (sticky_err != 0) {
        errno = sticky_err;
        return LIBCONVEYOR_ERROR;
    }
    if (!buf || count == 0) return 0;

    if (impl->read_buffer.capacity <= 1) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }

    char* ptr = static_cast<char*>(buf);
    ssize_t total_read = 0;
    off_t read_start_offset = impl->current_read_offset.load(std::memory_order_relaxed);
    const bool has_pending = impl->pending_segments_count.load(std::memory_order_acquire) > 0;

    bool covered_by_snoop = false;
    if (has_pending) {
        std::lock_guard<std::mutex> lock(impl->rotation_mutex);
        for (const auto& seg : impl->pending_segments) {
            if (!seg || !seg->data) continue;
            off_t seg_start = seg->file_offset.load(std::memory_order_relaxed);
            size_t seg_len = seg->is_sealed.load(std::memory_order_acquire)
                                 ? seg->sealed_size.load(std::memory_order_acquire)
                                 : seg->committed_bytes.load(std::memory_order_acquire);
            if (seg_start <= read_start_offset &&
                seg_start + static_cast<off_t>(seg_len) >= read_start_offset + static_cast<off_t>(count)) {
                covered_by_snoop = true;
                break;
            }
        }
    }

    // Phase 1: Read from prefetched RingBuffer (unless 100% covered by write-ahead snoop buffer)
    if (!covered_by_snoop) {
        std::unique_lock<std::mutex> read_lock(impl->read_mutex);

        if (impl->read_buffer_stale.exchange(false, std::memory_order_acq_rel)) {
            impl->read_generation++;
            impl->pending_skip_bytes = 0;
            if (impl->pread_in_flight) {
                impl->read_buffer.reset_buffer();
            } else {
                impl->read_buffer.clear();
            }
            impl->read_head_in_storage.store(read_start_offset, std::memory_order_relaxed);
            impl->read_eof_flag.store(false, std::memory_order_release);
            impl->last_pread_short = false;
        }

        // Adaptive growth for sequential reads or reads larger than current capacity
        if (read_start_offset == impl->last_read_end_offset) {
            impl->sequential_read_hits++;
        } else {
            impl->sequential_read_hits = 0;
        }

        if (impl->max_read_capacity > impl->read_buffer.capacity && !impl->pread_in_flight &&
            impl->pinned_read_views == 0) {
            if (count > impl->read_buffer.capacity ||
                (impl->sequential_read_hits >= 2 && impl->read_buffer.available_data() < count &&
                 impl->read_buffer.capacity < 65536)) {
                size_t target_cap = std::min(impl->max_read_capacity,
                                             std::max(impl->read_buffer.capacity * 2, count * 2));
                impl->read_buffer.resize(target_cap);
                impl->read_chunk_size = std::max(impl->read_chunk_size, target_cap / 2);
                impl->read_bdp_kf.current_bucket = impl->read_buffer.capacity;
            }
        }

        while (total_read < static_cast<ssize_t>(count) &&
               !impl->read_worker_stop_flag.load(std::memory_order_relaxed)) {
            size_t got = impl->read_buffer.read(ptr + total_read, count - static_cast<size_t>(total_read));
            total_read += static_cast<ssize_t>(got);

            // Proactive low-watermark prefetching (trigger when buffer is <= 50% full)
            if (!impl->read_eof_flag.load(std::memory_order_relaxed) &&
                !impl->last_pread_short &&
                impl->read_buffer.available_data() <= impl->read_buffer.capacity / 2) {
                impl->triggerReadTaskLocked();
            }

            if (total_read >= static_cast<ssize_t>(count)) {
                break;
            }

            if (impl->read_buffer.empty()) {
                int err = impl->stats.last_error_code.load(std::memory_order_acquire);
                if (err != 0) {
                    errno = err;
                    return LIBCONVEYOR_ERROR;
                }
                if (impl->read_eof_flag.load(std::memory_order_acquire)) {
                    break;
                }
                impl->last_pread_short = false;
                impl->triggerReadTaskLocked();
                impl->read_cv_consumer.wait(read_lock, [&]() {
                    return impl->read_buffer.available_data() > 0 ||
                           impl->read_worker_stop_flag.load(std::memory_order_relaxed) ||
                           impl->read_eof_flag.load(std::memory_order_acquire) ||
                           impl->stats.last_error_code.load(std::memory_order_acquire) != 0;
                });
                if (impl->stats.last_error_code.load(std::memory_order_acquire) != 0) {
                    errno = impl->stats.last_error_code.load(std::memory_order_acquire);
                    return LIBCONVEYOR_ERROR;
                }
            }
        }

        impl->last_read_end_offset = read_start_offset + total_read;
    }

    ssize_t phase1_read = total_read;

    // Phase 2: Snoop pending and active write segments in chronological order
    if (has_pending || impl->pending_segments_count.load(std::memory_order_acquire) > 0) {
        std::lock_guard<std::mutex> lock(impl->rotation_mutex);
        if (impl->active_segment && impl->active_segment->data) {
            off_t active_start = impl->active_segment->file_offset.load(std::memory_order_relaxed);
            size_t active_reserved = impl->active_segment->reserved_cursor.load(std::memory_order_acquire);
            off_t overlap_start = std::max(read_start_offset, active_start);
            off_t overlap_end = std::min(read_start_offset + static_cast<off_t>(count),
                                         active_start + static_cast<off_t>(active_reserved));
            if (overlap_start < overlap_end &&
                impl->active_segment->committed_bytes.load(std::memory_order_acquire) < active_reserved) {
                impl->seal_active_segment_locked();
            }
        }

        for (const auto& seg : impl->pending_segments) {
            if (!seg || !seg->data) continue;
            off_t seg_start = seg->file_offset.load(std::memory_order_relaxed);
            size_t seg_len = seg->is_sealed.load(std::memory_order_acquire)
                                 ? seg->sealed_size.load(std::memory_order_acquire)
                                 : seg->committed_bytes.load(std::memory_order_acquire);
            if (seg_len == 0) continue;

            off_t overlap_start = std::max(read_start_offset, seg_start);
            off_t overlap_end =
                std::min(read_start_offset + static_cast<off_t>(count), seg_start + static_cast<off_t>(seg_len));

            if (overlap_start < overlap_end) {
                if (seg->is_sealed.load(std::memory_order_acquire)) {
                    while (seg->committed_bytes.load(std::memory_order_acquire) < seg_len) {
                        std::this_thread::yield();
                    }
                }
                size_t dest_offset = static_cast<size_t>(overlap_start - read_start_offset);
                size_t src_offset = static_cast<size_t>(overlap_start - seg_start);
                size_t copy_len = static_cast<size_t>(overlap_end - overlap_start);
                std::memcpy(ptr + dest_offset, static_cast<const char*>(seg->data) + src_offset, copy_len);
                total_read = std::max(static_cast<ssize_t>(dest_offset + copy_len), total_read);
            }
        }
    }

    if (total_read > phase1_read) {
        std::lock_guard<std::mutex> read_lock(impl->read_mutex);
        off_t new_read_end = read_start_offset + static_cast<off_t>(total_read);
        if (covered_by_snoop && !impl->read_buffer.empty()) {
            impl->read_buffer.read(nullptr, static_cast<size_t>(total_read));
        }
        if (impl->read_buffer.empty() &&
            new_read_end > impl->read_head_in_storage.load(std::memory_order_relaxed)) {
            impl->read_generation++;
            impl->pending_skip_bytes = 0;
            if (impl->pread_in_flight) {
                impl->read_buffer.reset_buffer();
            } else {
                impl->read_buffer.clear();
            }
            impl->read_head_in_storage.store(new_read_end, std::memory_order_relaxed);
            impl->last_read_end_offset = new_read_end;
        }
    }

    if (total_read > 0) {
        off_t new_off = impl->current_read_offset.fetch_add(static_cast<off_t>(total_read), std::memory_order_relaxed) +
                        static_cast<off_t>(total_read);
        impl->current_file_offset.store(new_off, std::memory_order_relaxed);
    }

    return total_read;
}

off_t conveyor_lseek(conveyor_t* conv, off_t offset, int whence) {
    if (!conv) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);

    const off_t cur_file = impl->current_file_offset.load(std::memory_order_relaxed);
    if (whence == SEEK_CUR && offset == 0 && cur_file >= 0 &&
        cur_file == impl->current_read_offset.load(std::memory_order_relaxed) &&
        impl->write_epoch.load(std::memory_order_acquire) ==
            impl->read_buffer_write_epoch.load(std::memory_order_relaxed)) {
        return cur_file;
    }

    off_t new_offset = offset;
    if (whence == SEEK_SET) {
        new_offset = offset;
    } else if (whence == SEEK_CUR) {
        new_offset = cur_file + offset;
    } else if (whence == SEEK_END) {
        off_t storage_end = impl->ops.lseek ? impl->ops.lseek(impl->handle, 0, SEEK_END) : 0;
        if (storage_end < 0) storage_end = 0;
        off_t active_end = 0;
        {
            std::lock_guard<std::mutex> lock(impl->rotation_mutex);
            if (impl->active_segment) {
                size_t res_cur = std::min(impl->active_segment->reserved_cursor.load(std::memory_order_acquire),
                                          impl->active_segment->capacity);
                active_end = impl->active_segment->file_offset.load(std::memory_order_relaxed) +
                             static_cast<off_t>(res_cur);
            }
        }
        off_t logical_end = std::max({storage_end, impl->max_written_offset.load(std::memory_order_relaxed), active_end});
        new_offset = logical_end + offset;
    } else {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }

    if (new_offset < 0) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }

    if (new_offset == cur_file &&
        new_offset == impl->current_read_offset.load(std::memory_order_relaxed) &&
        impl->write_epoch.load(std::memory_order_acquire) ==
            impl->read_buffer_write_epoch.load(std::memory_order_relaxed)) {
        return new_offset;
    }

    // Seal active write segment if the write offset is changing
    if ((impl->flags & O_ACCMODE) != O_RDONLY) {
        std::lock_guard<std::mutex> lock(impl->rotation_mutex);
        if (impl->active_segment) {
            size_t res_cur = std::min(impl->active_segment->reserved_cursor.load(std::memory_order_relaxed),
                                      impl->active_segment->capacity);
            off_t seg_end = impl->active_segment->file_offset.load(std::memory_order_relaxed) +
                            static_cast<off_t>(res_cur);
            if (seg_end != new_offset) {
                impl->seal_active_segment_locked();
            }
        }
    }

    impl->current_file_offset.store(new_offset, std::memory_order_relaxed);
    impl->current_read_offset.store(new_offset, std::memory_order_relaxed);

    // Advance cursor in-window when possible; otherwise invalidate read cache and reposition storage read head
    {
        std::lock_guard<std::mutex> read_lock(impl->read_mutex);
        const uint64_t cur_w_epoch = impl->write_epoch.load(std::memory_order_acquire);
        const size_t avail = impl->read_buffer.available_data();
        const off_t buf_end = impl->read_head_in_storage.load(std::memory_order_relaxed);
        const off_t max_window_end =
            buf_end + (impl->pread_in_flight ? static_cast<off_t>(impl->pread_in_flight_bytes) : 0);

        if (cur_w_epoch == impl->read_buffer_write_epoch.load(std::memory_order_relaxed) &&
            (avail > 0 || impl->pread_in_flight) && buf_end >= static_cast<off_t>(avail)) {
            const off_t buf_unread_start =
                buf_end - static_cast<off_t>(avail) + static_cast<off_t>(impl->pending_skip_bytes);
            if (new_offset >= buf_unread_start && new_offset <= max_window_end) {
                if (new_offset <= buf_end) {
                    const size_t skip = static_cast<size_t>(new_offset - buf_unread_start);
                    if (skip > 0) {
                        impl->read_buffer.read(nullptr, skip);
                    }
                } else {
                    if (avail > 0) {
                        impl->read_buffer.read(nullptr, avail);
                    }
                    impl->pending_skip_bytes = static_cast<size_t>(new_offset - buf_end);
                }
                impl->last_read_end_offset = new_offset;
                if (!impl->pread_in_flight &&
                    !impl->read_eof_flag.load(std::memory_order_relaxed) &&
                    !impl->last_pread_short &&
                    impl->read_buffer.available_data() <= impl->read_buffer.capacity / 2) {
                    impl->triggerReadTaskLocked();
                }
                return new_offset;
            }
        }

        impl->read_generation++;
        impl->pending_skip_bytes = 0;
        if (impl->pread_in_flight) {
            impl->read_buffer.reset_buffer();
        } else {
            impl->read_buffer.clear();
        }
        impl->read_buffer_write_epoch.store(cur_w_epoch, std::memory_order_relaxed);
        impl->read_eof_flag.store(false, std::memory_order_release);
        impl->last_pread_short = false;
        impl->read_head_in_storage.store(new_offset, std::memory_order_relaxed);
        impl->last_read_end_offset = -1;
        impl->sequential_read_hits = 0;
    }

    return new_offset;
}

int conveyor_flush(conveyor_t* conv) {
    if (!conv) return LIBCONVEYOR_ERROR;
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);

    {
        std::lock_guard<std::mutex> lock(impl->rotation_mutex);
        if (impl->active_segment) {
            impl->seal_active_segment_locked();
        }
    }

    impl->triggerWriteTask();

    {
        std::unique_lock<std::mutex> flock(impl->flush_mutex);
        impl->flush_cv.wait(flock, [&]() {
            return impl->unqueued_sealed_segments.load(std::memory_order_acquire) == 0 &&
                   impl->pending_write_requests.load(std::memory_order_acquire) == 0 &&
                   impl->active_write_tasks.load(std::memory_order_acquire) == 0;
        });
    }

    int err = impl->stats.last_error_code.load(std::memory_order_acquire);
    if (err != 0) {
        errno = err;
        return LIBCONVEYOR_ERROR;
    }
    return 0;
}

int conveyor_get_stats(conveyor_t* conv, conveyor_stats_t* stats) {
    if (!conv || !stats) return -1;
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    stats->bytes_written = impl->stats.bytes_written.exchange(0, std::memory_order_relaxed);
    stats->bytes_read = impl->stats.bytes_read.exchange(0, std::memory_order_relaxed);

    size_t w_ops = impl->stats.write_ops_count.exchange(0, std::memory_order_relaxed);
    size_t w_lat = impl->stats.write_latency_us_sum.exchange(0, std::memory_order_relaxed);
    stats->avg_write_latency_ms = w_ops > 0 ? (w_lat / w_ops) / 1000 : 0;

    size_t r_ops = impl->stats.read_ops_count.exchange(0, std::memory_order_relaxed);
    size_t r_lat = impl->stats.read_latency_us_sum.exchange(0, std::memory_order_relaxed);
    stats->avg_read_latency_ms = r_ops > 0 ? (r_lat / r_ops) / 1000 : 0;

    stats->write_buffer_full_events = impl->stats.write_buffer_full_events.exchange(0, std::memory_order_relaxed);
    // Sticky error code remains set until conveyor_clear_error is called
    stats->last_error_code = impl->stats.last_error_code.load(std::memory_order_acquire);
    return 0;
}

int conveyor_get_last_error(conveyor_t* conv) {
    if (!conv) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    return impl->stats.last_error_code.load(std::memory_order_acquire);
}

int conveyor_clear_error(conveyor_t* conv) {
    if (!conv) return -1;
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    impl->stats.last_error_code.store(0, std::memory_order_release);
    return 0;
}

void* conveyor_get_buffer(conveyor_t* conv, size_t* size) {
    if (!conv) return nullptr;
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    SegmentPtr seg;
    if (!impl->free_segments.try_dequeue(seg)) {
        if (impl->allocate_and_enqueue_segment()) {
            impl->free_segments.try_dequeue(seg);
        }
    }
    if (seg) {
        if (size) *size = seg->capacity;
        seg->reset(0);
        {
            std::lock_guard<std::mutex> lock(impl->external_segments_mutex);
            impl->active_external_segments[seg->data] = seg;
        }
        return seg->data;
    }
    return nullptr;
}

ssize_t conveyor_submit_buffer(conveyor_t* conv, void* buf, size_t size, off_t offset) {
    if (!conv || !buf) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    int sticky_err = impl->stats.last_error_code.load(std::memory_order_acquire);
    if (sticky_err != 0) {
        errno = sticky_err;
        return LIBCONVEYOR_ERROR;
    }
    SegmentPtr seg;
    {
        std::lock_guard<std::mutex> lock(impl->external_segments_mutex);
        auto it = impl->active_external_segments.find(buf);
        if (it != impl->active_external_segments.end()) {
            seg = it->second;
            impl->active_external_segments.erase(it);
        }
    }

    if (!seg) {
        seg = std::make_shared<Segment>(buf, size, true, false);
    }

    seg->file_offset.store(offset, std::memory_order_relaxed);
    seg->reserved_cursor.store(size, std::memory_order_relaxed);
    seg->sealed_size.store(size, std::memory_order_relaxed);
    seg->committed_bytes.store(size, std::memory_order_release);
    seg->active_writers.store(0, std::memory_order_relaxed);
    seg->is_sealed.store(true, std::memory_order_release);

    off_t new_off = offset + static_cast<off_t>(size);
    off_t prev_max = impl->max_written_offset.load(std::memory_order_relaxed);
    while (new_off > prev_max &&
           !impl->max_written_offset.compare_exchange_weak(prev_max, new_off, std::memory_order_relaxed)) {
    }

    {
        std::lock_guard<std::mutex> lock(impl->rotation_mutex);
        impl->write_epoch.fetch_add(1, std::memory_order_release);
        impl->pending_segments.push_back(seg);
        impl->pending_segments_count.fetch_add(1, std::memory_order_release);
    }

    impl->unqueued_sealed_segments.fetch_add(1, std::memory_order_acq_rel);
    impl->enqueue_sealed_segment(seg);
    return static_cast<ssize_t>(size);
}

void conveyor_release_buffer(conveyor_t* conv, void* buf) {
    if (!conv || !buf) return;
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    SegmentPtr seg;
    {
        std::lock_guard<std::mutex> lock(impl->external_segments_mutex);
        auto it = impl->active_external_segments.find(buf);
        if (it != impl->active_external_segments.end()) {
            seg = it->second;
            impl->active_external_segments.erase(it);
        }
    }
    if (seg) {
        seg->reset(0);
        impl->free_segments.enqueue(seg);
        impl->free_segment_cv.notify_one();
    }
}

ssize_t conveyor_read_peek(conveyor_t* conv, size_t max_bytes, conveyor_read_view_t* view) {
    if (!conv || !view) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }
    view->data = nullptr;
    view->size = 0;
    view->_pin = nullptr;

    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    if ((impl->flags & O_ACCMODE) == O_WRONLY) {
        errno = EBADF;
        return LIBCONVEYOR_ERROR;
    }
    int sticky_err = impl->stats.last_error_code.load(std::memory_order_acquire);
    if (sticky_err != 0) {
        errno = sticky_err;
        return LIBCONVEYOR_ERROR;
    }
    if (max_bytes == 0) return 0;
    if (impl->read_buffer.capacity <= 1) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }

    const off_t read_start_offset = impl->current_read_offset.load(std::memory_order_relaxed);
    size_t clamp_limit = max_bytes;

    // 1. Zero-copy snoop into pending write segments if any exist
    if (impl->pending_segments_count.load(std::memory_order_acquire) > 0) {
        std::lock_guard<std::mutex> lock(impl->rotation_mutex);
        // Check in reverse chronological order so the most recent write wins
        for (auto it = impl->pending_segments.rbegin(); it != impl->pending_segments.rend(); ++it) {
            const auto& seg = *it;
            if (!seg || !seg->data) continue;
            off_t seg_start = seg->file_offset.load(std::memory_order_relaxed);
            size_t seg_len = seg->is_sealed.load(std::memory_order_acquire)
                                 ? seg->sealed_size.load(std::memory_order_acquire)
                                 : seg->committed_bytes.load(std::memory_order_acquire);
            if (seg_len == 0) continue;
            off_t seg_end = seg_start + static_cast<off_t>(seg_len);

            if (read_start_offset >= seg_start && read_start_offset < seg_end) {
                if (seg->is_sealed.load(std::memory_order_acquire)) {
                    while (seg->committed_bytes.load(std::memory_order_acquire) < seg_len) {
                        std::this_thread::yield();
                    }
                }
                size_t src_off = static_cast<size_t>(read_start_offset - seg_start);
                size_t avail = std::min(clamp_limit, static_cast<size_t>(seg_end - read_start_offset));
                auto* pin = new ReadViewPin();
                pin->write_seg = seg;
                pin->max_size = avail;
                view->data = static_cast<const char*>(seg->data) + src_off;
                view->size = avail;
                view->_pin = pin;
                return static_cast<ssize_t>(avail);
            }
            if (seg_start > read_start_offset) {
                size_t dist = static_cast<size_t>(seg_start - read_start_offset);
                if (dist < clamp_limit) {
                    clamp_limit = dist;
                }
            }
        }
    }

    // 2. Zero-copy pinned view into prefetched RingBuffer (contiguous up to ring wrap boundary)
    std::unique_lock<std::mutex> read_lock(impl->read_mutex);

    if (impl->read_buffer_stale.exchange(false, std::memory_order_acq_rel)) {
        impl->read_generation++;
        impl->pending_skip_bytes = 0;
        if (impl->pread_in_flight) {
            impl->read_buffer.reset_buffer();
        } else {
            impl->read_buffer.clear();
        }
        impl->read_head_in_storage.store(read_start_offset, std::memory_order_relaxed);
        impl->read_eof_flag.store(false, std::memory_order_release);
        impl->last_pread_short = false;
    }

    if (read_start_offset == impl->last_read_end_offset) {
        impl->sequential_read_hits++;
    } else {
        impl->sequential_read_hits = 0;
    }

    while (impl->read_buffer.empty() &&
           !impl->read_worker_stop_flag.load(std::memory_order_relaxed)) {
        int err = impl->stats.last_error_code.load(std::memory_order_acquire);
        if (err != 0) {
            errno = err;
            return LIBCONVEYOR_ERROR;
        }
        if (impl->read_eof_flag.load(std::memory_order_acquire)) {
            return 0;
        }
        impl->last_pread_short = false;
        impl->triggerReadTaskLocked();
        impl->read_cv_consumer.wait(read_lock, [&]() {
            return impl->read_buffer.available_data() > 0 ||
                   impl->read_worker_stop_flag.load(std::memory_order_relaxed) ||
                   impl->read_eof_flag.load(std::memory_order_acquire) ||
                   impl->stats.last_error_code.load(std::memory_order_acquire) != 0;
        });
        err = impl->stats.last_error_code.load(std::memory_order_acquire);
        if (err != 0) {
            errno = err;
            return LIBCONVEYOR_ERROR;
        }
    }

    if (impl->read_buffer.empty()) {
        return 0;
    }

    size_t contig = std::min(clamp_limit, impl->read_buffer.contiguous_readable_bytes());
    auto* pin = new ReadViewPin();
    pin->ring_buf = impl->read_buffer.buffer;
    pin->max_size = contig;
    impl->pinned_read_views++;

    view->data = impl->read_buffer.buffer.get() + impl->read_buffer.tail;
    view->size = contig;
    view->_pin = pin;
    return static_cast<ssize_t>(contig);
}

int conveyor_read_consume(conveyor_t* conv, conveyor_read_view_t* view, size_t bytes_consumed) {
    if (!conv || !view) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    std::unique_ptr<ReadViewPin> pin(static_cast<ReadViewPin*>(view->_pin));
    view->_pin = nullptr;
    view->data = nullptr;
    view->size = 0;

    if (!pin) return 0;

    if (bytes_consumed > pin->max_size) {
        bytes_consumed = pin->max_size;
    }

    const off_t read_start_offset = impl->current_read_offset.load(std::memory_order_relaxed);

    if (pin->ring_buf) {
        std::lock_guard<std::mutex> read_lock(impl->read_mutex);
        if (impl->pinned_read_views > 0) {
            impl->pinned_read_views--;
        }
        if (bytes_consumed > 0 && impl->read_buffer.buffer.get() == pin->ring_buf.get()) {
            impl->read_buffer.read(nullptr, bytes_consumed);
            impl->last_read_end_offset = read_start_offset + static_cast<off_t>(bytes_consumed);
            if (!impl->read_eof_flag.load(std::memory_order_relaxed) &&
                !impl->last_pread_short &&
                impl->read_buffer.available_data() <= impl->read_buffer.capacity / 2) {
                impl->triggerReadTaskLocked();
            }
        }
    } else if (pin->write_seg && bytes_consumed > 0) {
        std::lock_guard<std::mutex> read_lock(impl->read_mutex);
        off_t new_read_end = read_start_offset + static_cast<off_t>(bytes_consumed);
        if (!impl->read_buffer.empty()) {
            impl->read_buffer.read(nullptr, bytes_consumed);
        }
        if (impl->read_buffer.empty() &&
            new_read_end > impl->read_head_in_storage.load(std::memory_order_relaxed)) {
            impl->read_generation++;
            impl->pending_skip_bytes = 0;
            if (impl->pread_in_flight) {
                impl->read_buffer.reset_buffer();
            } else {
                impl->read_buffer.clear();
            }
            impl->read_head_in_storage.store(new_read_end, std::memory_order_relaxed);
            impl->last_read_end_offset = new_read_end;
        }
    }

    if (bytes_consumed > 0) {
        off_t new_off = impl->current_read_offset.fetch_add(static_cast<off_t>(bytes_consumed),
                                                            std::memory_order_relaxed) +
                        static_cast<off_t>(bytes_consumed);
        impl->current_file_offset.store(new_off, std::memory_order_relaxed);
    }

    return 0;
}

} // extern "C"
