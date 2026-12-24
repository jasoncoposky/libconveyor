#include "libconveyor/conveyor.h"
#include "libconveyor/detail/ThreadPool.hpp"
#include "libconveyor/detail/buffer_pool.hpp"
#include "libconveyor/detail/read_pipeline.hpp"
#include "libconveyor/detail/telemetry.hpp"
#include "libconveyor/detail/write_pipeline.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

#ifdef LIBCONVEYOR_USE_TELOS
#include "conveyor_telos.h"
#endif

#ifndef O_ACCMODE
#define O_ACCMODE (O_RDONLY | O_WRONLY | O_RDWR)
#endif

namespace libconveyor {

struct ReadViewPin {
    ReadSegmentPtr read_seg;
    SegmentPtr write_seg;
    size_t max_size = 0;
};

struct ConveyorImpl {
    storage_handle_t handle = nullptr;
    int flags = 0;
    storage_operations_t ops{};
    std::shared_ptr<ThreadPool> thread_pool;

    alignas(64) std::atomic<off_t> current_file_offset{0};
    alignas(64) std::atomic<off_t> current_read_offset{0};
    alignas(64) std::atomic<off_t> logical_append_pos{0};
    std::atomic<off_t> max_written_offset{0};
    alignas(64) std::atomic<uint64_t> write_epoch{0};
    std::atomic<uint64_t> read_buffer_write_epoch{0};

    Telemetry stats;
    ReadPipeline read_pipe;
    WritePipeline write_pipe;

    ConveyorImpl(size_t init_w_cap,
                 size_t max_w_cap,
                 size_t init_r_cap,
                 size_t max_r_cap,
                 size_t w_chunk,
                 size_t r_chunk) {
        thread_pool = ThreadPool::get_shared_instance();
        read_pipe.init(init_r_cap, max_r_cap, r_chunk, thread_pool, &stats);
        write_pipe.init(init_w_cap,
                        max_w_cap,
                        w_chunk,
                        thread_pool,
                        &stats,
                        &read_pipe,
                        &current_file_offset,
                        &logical_append_pos,
                        &max_written_offset,
                        &write_epoch);
    }

    ~ConveyorImpl() {
        stop_workers();
    }

    void stop_workers() {
        write_pipe.stop_and_wait();
        read_pipe.stop_and_wait();
    }
};

} // namespace libconveyor

using namespace libconveyor;

extern "C" {

conveyor_t* conveyor_create(const conveyor_config_t* cfg) {
    if (!cfg) return nullptr;

#ifdef LIBCONVEYOR_USE_TELOS
    PipelinePlan plan = conveyor_pipeline_plan_config(
        static_cast<uint64_t>(cfg->initial_write_size),
        static_cast<uint64_t>(cfg->max_write_size),
        static_cast<uint64_t>(cfg->initial_read_size),
        static_cast<uint64_t>(cfg->max_read_size),
        static_cast<uint64_t>(cfg->write_chunk_size),
        static_cast<uint64_t>(cfg->read_chunk_size));
    size_t init_w = static_cast<size_t>(plan.init_write_cap);
    size_t max_w = static_cast<size_t>(plan.max_write_cap);
    size_t init_r = static_cast<size_t>(plan.init_read_cap);
    size_t max_r = static_cast<size_t>(plan.max_read_cap);
    size_t w_chunk = static_cast<size_t>(plan.write_chunk);
    size_t r_chunk = static_cast<size_t>(plan.read_chunk);
#else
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
        default_r_chunk = (init_r >= 2 * 1024 * 1024) ? (init_r / 2) : init_r;
    }
    size_t r_chunk = (cfg->read_chunk_size > 0) ? cfg->read_chunk_size : default_r_chunk;
#endif

    auto* impl = new ConveyorImpl(init_w, max_w, init_r, max_r, w_chunk, r_chunk);
    impl->handle = cfg->handle;
    impl->flags = cfg->flags;
    impl->ops = cfg->ops;

    impl->read_pipe.handle = cfg->handle;
    impl->read_pipe.ops = cfg->ops;
    impl->write_pipe.handle = cfg->handle;
    impl->write_pipe.flags = cfg->flags;
    impl->write_pipe.ops = cfg->ops;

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
    const off_t start_pos = impl->current_file_offset.load(std::memory_order_relaxed);
    impl->current_read_offset.store(start_pos, std::memory_order_relaxed);
    impl->read_pipe.head_in_storage.store(start_pos, std::memory_order_relaxed);

    // Proactive read-ahead if opened in read-only mode or with read-intent buffer sizing
    if (init_r > 0 && ((impl->flags & O_ACCMODE) == O_RDONLY ||
                       (impl->handle != nullptr && (impl->flags & O_ACCMODE) == O_RDWR &&
                        init_r > init_w && !(impl->flags & (O_CREAT | O_TRUNC))))) {
        std::lock_guard<std::mutex> lock(impl->read_pipe.mutex);
        impl->read_pipe.dispatch_locked();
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
    int sticky_err = impl->stats.last_error();
    if (sticky_err != 0) {
        errno = sticky_err;
        return LIBCONVEYOR_ERROR;
    }
    if (!buf || count == 0) return 0;

    auto& wp = impl->write_pipe;
    size_t max_allowed = std::max(wp.write_chunk_size, wp.max_write_capacity);
    if (count > max_allowed) {
        errno = EMSGSIZE;
        return LIBCONVEYOR_ERROR;
    }

    impl->write_epoch.fetch_add(1, std::memory_order_release);
    const char* in_ptr = static_cast<const char*>(buf);
    size_t total_written = 0;

    while (total_written < count) {
        sticky_err = impl->stats.last_error();
        if (sticky_err != 0) {
            errno = sticky_err;
            return LIBCONVEYOR_ERROR;
        }

        size_t remaining = count - total_written;
        Segment* raw_seg = nullptr;
        size_t offset_in_seg = 0;
        size_t reservation = 0;

        // 1. Lock-free fast path reservation
        if (wp.fast_active_seg.load(std::memory_order_relaxed) != nullptr) {
            wp.active_fast_writers.fetch_add(1, std::memory_order_seq_cst);
            raw_seg = wp.fast_active_seg.load(std::memory_order_acquire);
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
                        wp.fast_active_seg.compare_exchange_strong(
                            expected_seg, nullptr, std::memory_order_release, std::memory_order_relaxed);
                    }
                }
            }
            wp.active_fast_writers.fetch_sub(1, std::memory_order_release);
        }

        // 2. Slow path: segment rotation / allocation / backpressure wait
        if (reservation == 0) {
            std::unique_lock<std::mutex> lock(wp.rotation_mutex);
            SegmentPtr seg = wp.active_segment;
            if (seg && !seg->is_sealed.load(std::memory_order_relaxed) &&
                seg->reserved_cursor.load(std::memory_order_relaxed) < seg->capacity) {
                continue;
            }

            if (seg) {
                wp.seal_active_segment_locked();
            }

            SegmentPtr next_seg;
            while (!wp.free_segments.try_dequeue(next_seg)) {
                if (wp.allocate_and_enqueue_segment()) {
                    continue;
                }
                impl->stats.record_buffer_full();
                wp.trigger_worker();

                auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                bool got_segment = wp.free_segment_cv.wait_until(lock, deadline, [&]() {
                    return wp.stop_flag.load(std::memory_order_relaxed) ||
                           impl->stats.last_error() != 0 ||
                           wp.free_segments.try_dequeue(next_seg);
                });

                if (impl->stats.last_error() != 0) {
                    errno = impl->stats.last_error();
                    return LIBCONVEYOR_ERROR;
                }
                if (wp.stop_flag.load(std::memory_order_relaxed)) {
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
            wp.pending_segments.push_back(next_seg);
            wp.pending_segments_count.fetch_add(1, std::memory_order_release);
            wp.active_segment = next_seg;
            wp.fast_active_seg.store(next_seg.get(), std::memory_order_seq_cst);
            continue;
        }

        // 3. Perform memory copy completely outside of rotation_mutex
        std::memcpy(static_cast<char*>(raw_seg->data) + offset_in_seg, in_ptr + total_written, reservation);
        total_written += reservation;

        // 4. Commit bytes and release writer reference; enqueue if last reference after seal
        raw_seg->committed_bytes.fetch_add(reservation, std::memory_order_release);
        if (offset_in_seg + reservation == raw_seg->capacity) {
            std::lock_guard<std::mutex> lock(wp.rotation_mutex);
            if (wp.active_segment.get() == raw_seg) {
                wp.seal_active_segment_locked();
            }
        }

        if (raw_seg->active_writers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            wp.enqueue_sealed_segment(raw_seg->shared_from_this());
        } else if (offset_in_seg == 0) {
            wp.trigger_worker(true);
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
    int sticky_err = impl->stats.last_error();
    if (sticky_err != 0) {
        errno = sticky_err;
        return LIBCONVEYOR_ERROR;
    }
    if (!buf || count == 0) return 0;

    auto& rp = impl->read_pipe;
    auto& wp = impl->write_pipe;
    if (!rp.enabled()) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }

    char* ptr = static_cast<char*>(buf);
    ssize_t total_read = 0;
    const off_t read_start_offset = impl->current_read_offset.load(std::memory_order_relaxed);
    const bool has_pending = wp.pending_segments_count.load(std::memory_order_acquire) > 0;

    bool covered_by_snoop = false;
    if (has_pending) {
        std::lock_guard<std::mutex> lock(wp.rotation_mutex);
        for (const auto& seg : wp.pending_segments) {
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

    // Phase 1: Read from prefetched ReadSegment queue (unless 100% covered by write-ahead snoop)
    if (!covered_by_snoop) {
        std::unique_lock<std::mutex> read_lock(rp.mutex);

        if (rp.stale_flag.exchange(false, std::memory_order_acq_rel)) {
            rp.invalidate_locked(read_start_offset);
        }

        rp.maybe_adapt_on_read_locked(read_start_offset, count);

        while (total_read < static_cast<ssize_t>(count) &&
               !rp.stop_flag.load(std::memory_order_relaxed)) {
            if (!rp.wait_for_front_data_locked(read_lock)) {
                int err = impl->stats.last_error();
                if (err != 0) {
                    errno = err;
                    return LIBCONVEYOR_ERROR;
                }
                break;
            }

            auto& front = rp.queue.front();
            size_t avail = front->valid_bytes - front->consumed_bytes;
            size_t take = std::min(avail, count - static_cast<size_t>(total_read));
            std::memcpy(ptr + total_read, front->buffer.get() + front->consumed_bytes, take);
            front->consumed_bytes += take;
            total_read += static_cast<ssize_t>(take);

            if (front->consumed_bytes >= front->valid_bytes) {
                bool was_short = front->is_short;
                rp.queue.pop_front();
                if (was_short) {
                    rp.last_pread_short = false;
                }
            }
            rp.recompute_queued_bytes_locked();

            // Proactive parallel prefetch when buffered data <= 50% target_capacity
            if (!rp.eof_flag.load(std::memory_order_relaxed) &&
                !rp.last_pread_short &&
                rp.queued_bytes <= rp.target_capacity / 2) {
                rp.dispatch_locked();
            }
        }

        rp.last_read_end_offset = read_start_offset + total_read;
    }

    const ssize_t phase1_read = total_read;

    // Phase 2: Snoop pending and active write segments in chronological order
    if (has_pending || wp.pending_segments_count.load(std::memory_order_acquire) > 0) {
        std::lock_guard<std::mutex> lock(wp.rotation_mutex);
        if (wp.active_segment && wp.active_segment->data) {
            off_t active_start = wp.active_segment->file_offset.load(std::memory_order_relaxed);
            size_t active_reserved = wp.active_segment->reserved_cursor.load(std::memory_order_acquire);
            off_t overlap_start = std::max(read_start_offset, active_start);
            off_t overlap_end = std::min(read_start_offset + static_cast<off_t>(count),
                                         active_start + static_cast<off_t>(active_reserved));
            if (overlap_start < overlap_end &&
                wp.active_segment->committed_bytes.load(std::memory_order_acquire) < active_reserved) {
                wp.seal_active_segment_locked();
            }
        }

        for (const auto& seg : wp.pending_segments) {
            if (!seg || !seg->data) continue;
            off_t seg_start = seg->file_offset.load(std::memory_order_relaxed);
            size_t seg_len = seg->is_sealed.load(std::memory_order_acquire)
                                 ? seg->sealed_size.load(std::memory_order_acquire)
                                 : seg->committed_bytes.load(std::memory_order_acquire);
            if (seg_len == 0) continue;

#ifdef LIBCONVEYOR_USE_TELOS
            constexpr size_t kTelosMaxSlice = 1073741824ULL;
            if (read_start_offset >= 0 && seg_start >= 0 &&
                count <= kTelosMaxSlice && seg_len <= kTelosMaxSlice) {
                SnoopOverlap ov = conveyor_snoop_overlap(
                    static_cast<int64_t>(read_start_offset),
                    static_cast<int64_t>(count),
                    static_cast<int64_t>(seg_start),
                    static_cast<int64_t>(seg_len));
                if (ov.valid) {
                    if (seg->is_sealed.load(std::memory_order_acquire)) {
                        while (seg->committed_bytes.load(std::memory_order_acquire) < seg_len) {
                            std::this_thread::yield();
                        }
                    }
                    telos_mut_slice_u8 dst_sl{
                        reinterpret_cast<uint8_t*>(ptr),
                        static_cast<int64_t>(count)
                    };
                    telos_slice_u8 seg_sl{
                        static_cast<const uint8_t*>(seg->data),
                        static_cast<int64_t>(seg_len)
                    };
                    int64_t end_off = conveyor_pipeline_snoop_copy(
                        dst_sl,
                        seg_sl,
                        static_cast<int64_t>(read_start_offset),
                        static_cast<int64_t>(seg_start),
                        static_cast<int64_t>(seg_len));
                    total_read = std::max(static_cast<ssize_t>(end_off), total_read);
                }
                continue;
            }
#endif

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
        std::lock_guard<std::mutex> read_lock(rp.mutex);
        off_t new_read_end = read_start_offset + static_cast<off_t>(total_read);
        if (covered_by_snoop && !rp.queue.empty()) {
            rp.skip_bytes_locked(static_cast<size_t>(total_read));
        }
        if (rp.queue.empty() &&
            new_read_end > rp.head_in_storage.load(std::memory_order_relaxed)) {
            rp.invalidate_locked(new_read_end);
            rp.last_read_end_offset = new_read_end;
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
    auto& wp = impl->write_pipe;
    auto& rp = impl->read_pipe;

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
            std::lock_guard<std::mutex> lock(wp.rotation_mutex);
            if (wp.active_segment) {
                size_t res_cur = std::min(wp.active_segment->reserved_cursor.load(std::memory_order_acquire),
                                          wp.active_segment->capacity);
                active_end = wp.active_segment->file_offset.load(std::memory_order_relaxed) +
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
        std::lock_guard<std::mutex> lock(wp.rotation_mutex);
        if (wp.active_segment) {
            size_t res_cur = std::min(wp.active_segment->reserved_cursor.load(std::memory_order_relaxed),
                                      wp.active_segment->capacity);
            off_t seg_end = wp.active_segment->file_offset.load(std::memory_order_relaxed) +
                            static_cast<off_t>(res_cur);
            if (seg_end != new_offset) {
                wp.seal_active_segment_locked();
            }
        }
    }

    impl->current_file_offset.store(new_offset, std::memory_order_relaxed);
    impl->current_read_offset.store(new_offset, std::memory_order_relaxed);

    // Advance cursor in-window when possible; otherwise invalidate read segments and reposition
    {
        std::lock_guard<std::mutex> read_lock(rp.mutex);
        const uint64_t cur_w_epoch = impl->write_epoch.load(std::memory_order_acquire);
        if (cur_w_epoch == impl->read_buffer_write_epoch.load(std::memory_order_relaxed) &&
            !rp.stale_flag.load(std::memory_order_acquire) &&
            rp.try_seek_in_window_locked(new_offset)) {
            return new_offset;
        }
        rp.stale_flag.store(false, std::memory_order_relaxed);
        rp.invalidate_locked(new_offset);
        impl->read_buffer_write_epoch.store(cur_w_epoch, std::memory_order_relaxed);
    }

    return new_offset;
}

int conveyor_flush(conveyor_t* conv) {
    if (!conv) return LIBCONVEYOR_ERROR;
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    auto& wp = impl->write_pipe;

    {
        std::lock_guard<std::mutex> lock(wp.rotation_mutex);
        if (wp.active_segment) {
            wp.seal_active_segment_locked();
        }
    }

    wp.trigger_worker();

    {
        std::unique_lock<std::mutex> flock(wp.flush_mutex);
        wp.flush_cv.wait(flock, [&]() {
            return wp.unqueued_sealed.load(std::memory_order_acquire) == 0 &&
                   wp.pending_requests.load(std::memory_order_acquire) == 0 &&
                   wp.active_tasks.load(std::memory_order_acquire) == 0;
        });
    }

    int err = impl->stats.last_error();
    if (err != 0) {
        errno = err;
        return LIBCONVEYOR_ERROR;
    }
    return 0;
}

int conveyor_get_stats(conveyor_t* conv, conveyor_stats_t* stats) {
    if (!conv || !stats) return -1;
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    impl->stats.snapshot_and_reset(stats);
    return 0;
}

int conveyor_get_last_error(conveyor_t* conv) {
    if (!conv) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    return impl->stats.last_error();
}

int conveyor_clear_error(conveyor_t* conv) {
    if (!conv) return -1;
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    impl->stats.clear_error();
    return 0;
}

void* conveyor_get_buffer(conveyor_t* conv, size_t* size) {
    if (!conv) return nullptr;
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    auto& wp = impl->write_pipe;
    SegmentPtr seg;
    if (!wp.free_segments.try_dequeue(seg)) {
        if (wp.allocate_and_enqueue_segment()) {
            wp.free_segments.try_dequeue(seg);
        }
    }
    if (seg) {
        if (size) *size = seg->capacity;
        seg->reset(0);
        {
            std::lock_guard<std::mutex> lock(wp.external_segments_mutex);
            wp.active_external_segments[seg->data] = seg;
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
    int sticky_err = impl->stats.last_error();
    if (sticky_err != 0) {
        errno = sticky_err;
        return LIBCONVEYOR_ERROR;
    }
    auto& wp = impl->write_pipe;
    SegmentPtr seg;
    {
        std::lock_guard<std::mutex> lock(wp.external_segments_mutex);
        auto it = wp.active_external_segments.find(buf);
        if (it != wp.active_external_segments.end()) {
            seg = it->second;
            wp.active_external_segments.erase(it);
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
        std::lock_guard<std::mutex> lock(wp.rotation_mutex);
        impl->write_epoch.fetch_add(1, std::memory_order_release);
        wp.pending_segments.push_back(seg);
        wp.pending_segments_count.fetch_add(1, std::memory_order_release);
    }

    wp.unqueued_sealed.fetch_add(1, std::memory_order_acq_rel);
    wp.enqueue_sealed_segment(seg);
    return static_cast<ssize_t>(size);
}

void conveyor_release_buffer(conveyor_t* conv, void* buf) {
    if (!conv || !buf) return;
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    auto& wp = impl->write_pipe;
    SegmentPtr seg;
    {
        std::lock_guard<std::mutex> lock(wp.external_segments_mutex);
        auto it = wp.active_external_segments.find(buf);
        if (it != wp.active_external_segments.end()) {
            seg = it->second;
            wp.active_external_segments.erase(it);
        }
    }
    if (seg) {
        seg->reset(0);
        wp.free_segments.enqueue(seg);
        wp.free_segment_cv.notify_one();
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
    int sticky_err = impl->stats.last_error();
    if (sticky_err != 0) {
        errno = sticky_err;
        return LIBCONVEYOR_ERROR;
    }
    if (max_bytes == 0) return 0;

    auto& rp = impl->read_pipe;
    auto& wp = impl->write_pipe;
    if (!rp.enabled()) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }

    const off_t read_start_offset = impl->current_read_offset.load(std::memory_order_relaxed);
    size_t clamp_limit = max_bytes;

    // 1. Zero-copy snoop into pending write segments if any exist
    if (wp.pending_segments_count.load(std::memory_order_acquire) > 0) {
        std::lock_guard<std::mutex> lock(wp.rotation_mutex);
        for (auto it = wp.pending_segments.rbegin(); it != wp.pending_segments.rend(); ++it) {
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

    // 2. Zero-copy pinned view into front prefetched ReadSegment (contiguous up to segment boundary)
    std::unique_lock<std::mutex> read_lock(rp.mutex);

    if (rp.stale_flag.exchange(false, std::memory_order_acq_rel)) {
        rp.invalidate_locked(read_start_offset);
    }

    if (read_start_offset == rp.last_read_end_offset) {
        rp.sequential_read_hits++;
    } else {
        rp.sequential_read_hits = 0;
    }

    if (!rp.wait_for_front_data_locked(read_lock)) {
        int err = impl->stats.last_error();
        if (err != 0) {
            errno = err;
            return LIBCONVEYOR_ERROR;
        }
        return 0;
    }

    auto front = rp.queue.front();
    size_t avail = std::min(clamp_limit, front->valid_bytes - front->consumed_bytes);
    auto* pin = new ReadViewPin();
    pin->read_seg = front;
    pin->max_size = avail;

    view->data = front->buffer.get() + front->consumed_bytes;
    view->size = avail;
    view->_pin = pin;
    return static_cast<ssize_t>(avail);
}

int conveyor_read_consume(conveyor_t* conv, conveyor_read_view_t* view, size_t bytes_consumed) {
    if (!conv || !view) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);
    auto& rp = impl->read_pipe;

    std::unique_ptr<ReadViewPin> pin(static_cast<ReadViewPin*>(view->_pin));
    view->_pin = nullptr;
    view->data = nullptr;
    view->size = 0;

    if (!pin) return 0;

    if (bytes_consumed > pin->max_size) {
        bytes_consumed = pin->max_size;
    }

    const off_t read_start_offset = impl->current_read_offset.load(std::memory_order_relaxed);

    if (pin->read_seg) {
        if (bytes_consumed > 0) {
            std::lock_guard<std::mutex> read_lock(rp.mutex);
            if (!rp.queue.empty() && rp.queue.front().get() == pin->read_seg.get()) {
                auto& front = rp.queue.front();
                front->consumed_bytes += bytes_consumed;
                if (front->consumed_bytes >= front->valid_bytes) {
                    bool was_short = front->is_short;
                    rp.queue.pop_front();
                    if (was_short) {
                        rp.last_pread_short = false;
                    }
                }
                rp.recompute_queued_bytes_locked();
                rp.last_read_end_offset = read_start_offset + static_cast<off_t>(bytes_consumed);
                if (!rp.eof_flag.load(std::memory_order_relaxed) &&
                    !rp.last_pread_short &&
                    rp.queued_bytes <= rp.target_capacity / 2) {
                    rp.dispatch_locked();
                }
            }
        }
    } else if (pin->write_seg && bytes_consumed > 0) {
        std::lock_guard<std::mutex> read_lock(rp.mutex);
        off_t new_read_end = read_start_offset + static_cast<off_t>(bytes_consumed);
        if (!rp.queue.empty()) {
            rp.skip_bytes_locked(bytes_consumed);
        }
        if (rp.queue.empty() &&
            new_read_end > rp.head_in_storage.load(std::memory_order_relaxed)) {
            rp.invalidate_locked(new_read_end);
            rp.last_read_end_offset = new_read_end;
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
