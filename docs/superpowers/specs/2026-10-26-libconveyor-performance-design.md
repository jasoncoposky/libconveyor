# libconveyor Core Performance & Consistency Optimization Design

**Date:** 2026-10-26  
**Scope:** Phase 1 — `libconveyor` core library (`src/conveyor.cpp`, `include/libconveyor/detail/ring_buffer.h`, `include/libconveyor/conveyor.h`, `src/ThreadPool.cpp`)

---

## 1. Objectives

1. **True Lock-Free Write Hot Path:** Eliminate the `rotation_mutex` lock acquisition on every `conveyor_write` call so multi-threaded writers reserve space and copy into the active segment concurrently without mutex serialization.
2. **Eliminate False Sharing & Race Conditions in `Segment`:** Separate hot atomic fields (`reserved_cursor`, `committed_bytes`, state flags) onto distinct 64-byte cache lines and replace the racy `ref_count`/`is_full` check with a deterministic `reserved_cursor` + `committed_bytes` state machine.
3. **Adaptive Segment Pool & Backpressure:** Honor `cfg->max_write_size`, size segments appropriately for small and large configurations, and block on a condition variable (`free_segment_cv`) with a 30-second timeout (`ETIMEDOUT`) when the segment pool is saturated instead of silently returning partial/0-byte writes.
4. **Zero-Allocation, Single-Copy Read Path:** Eliminate the per-task 32 MB `temp_buffer` allocation and intermediate `memcpy` in `readWorkerTask` by executing `ops.pread` directly into `RingBuffer`'s contiguous writable span, guarded by a generation counter and `std::shared_ptr<char[]>` backing storage.
5. **Proactive Watermark Prefetching & Adaptive Read Growth:** Trigger background prefetching when `read_buffer.available_data() <= read_buffer.capacity / 2` (and proactively on creation when opened for reading), and grow `read_buffer` up to `cfg->max_read_size` under sequential read demand or large reads.
6. **Full Snoop Consistency & `conveyor_lseek` Correctness:** Track in-flight segments in `pending_segments` so `conveyor_read` snoops both queued and active segments in chronological order, advance `current_file_offset` on reads, and make `conveyor_lseek` properly handle `SEEK_SET`/`SEEK_CUR`/`SEEK_END`, seal non-contiguous write segments, and invalidate stale read buffers.
7. **Event-Driven Worker Scheduling:** Replace `std::this_thread::yield()` spin loops and `100us` worker sleeps with condition variable notifications (`flush_cv`) and bounded worker tasks per `ConveyorImpl`.

---

## 2. Architecture & Component Design

```mermaid
flowchart LR
    subgraph Producers["Application Threads (Producers)"]
        W["conveyor_write()"]
        R["conveyor_read()"]
        S["conveyor_lseek()"]
    end

    subgraph WritePath["Write Engine"]
        AS["fast_active_seg (atomic Segment*)"]
        FP["free_segments (ConcurrentQueue)"]
        WQ["write_queue (ConcurrentQueue)"]
        PS["pending_segments (Snoop Registry)"]
    end

    subgraph ReadPath["Read Engine"]
        RB["RingBuffer (shared_ptr<char[]>)"]
    end

    subgraph Workers["Citor ThreadPool Workers"]
        WW["writeWorkerTask()"]
        RW["readWorkerTask()"]
    end

    W -->|"1. Lock-free CAS reserve + memcpy"| AS
    AS -->|"2. Seal when full / lseek / flush"| WQ
    AS -.->|"Tracked until pwrite done"| PS
    WQ -->|"3. Dequeue"| WW
    WW -->|"4. ops.pwrite() & recycle"| FP
    RW -->|"Direct ops.pread() into span"| RB
    R -->|"1. Copy from RingBuffer"| RB
    R -->|"2. Snoop overlays"| PS
    R -->|"3. Snoop active"| AS
    S -->|"Seal active & update read_generation"| RB
```

### 2.1. Cache-Aligned `Segment` State Machine
```cpp
struct Segment {
    // Cache Line 0: Read-mostly metadata
    void* data = nullptr;
    size_t capacity = 0;
    std::atomic<off_t> file_offset{0};
    bool owns_memory = true;
    bool from_pool = true;

    // Cache Line 1: Producer reservation cursor
    alignas(64) std::atomic<size_t> reserved_cursor{0};
    std::atomic<size_t> sealed_size{0};

    // Cache Line 2: Completion tracking & state
    alignas(64) std::atomic<size_t> committed_bytes{0};
    std::atomic<bool> is_sealed{false};
    std::atomic<bool> is_enqueued{false};
};
```
* **Reservation:** Producers atomically CAS `reserved_cursor` from `cur` to `cur + reservation` (where `reservation = std::min(remaining, capacity - cur)`). If `cur + reservation == capacity`, the reserving thread immediately sets `sealed_size.store(capacity)` and `is_sealed.store(true, std::memory_order_release)`.
* **Commit & Enqueue:** After `std::memcpy((char*)seg->data + cur, src, reservation)`, the producer executes `size_t done = seg->committed_bytes.fetch_add(reservation, std::memory_order_acq_rel) + reservation`. If `seg->is_sealed.load(std::memory_order_acquire)` and `done == seg->sealed_size.load(std::memory_order_relaxed)`, it transitions `seg->is_enqueued.exchange(true, std::memory_order_acq_rel)` and enqueues `seg` to `write_queue`.
* **External Seal (`flush` / `lseek` / rotation):** Under `rotation_mutex`, if an active segment is partially filled (`reserved_cursor > 0`) and needs to be sealed early, the rotator prevents new reservations by setting `reserved_cursor` to `capacity` via `exchange(capacity)` (recording the actual `actual_reserved` bytes in `sealed_size`), marks `is_sealed = true`, and if `committed_bytes.load(std::memory_order_acquire) == actual_reserved`, enqueues `seg` immediately; otherwise, the last in-flight writer's `committed_bytes.fetch_add` will observe `done == sealed_size` and enqueue `seg`.

### 2.2. Lock-Free `conveyor_write` Fast Path & Backpressure
1. **Error Check:** Check `stats.last_error_code.load(std::memory_order_relaxed)`. If non-zero, set `errno` and return `LIBCONVEYOR_ERROR`.
2. **Fast-Path Reservation:**
   * Increment `active_writers` (`fetch_add(1, std::memory_order_acquire)`) or hold a lightweight reader Epoch/pin so `fast_active_seg` remains valid during inspection.
   * Load `Segment* seg = fast_active_seg.load(std::memory_order_acquire)`.
   * Attempt lock-free CAS on `seg->reserved_cursor` while `cur < seg->capacity` and `!seg->is_sealed.load(std::memory_order_relaxed)`.
3. **Slow-Path Rotation & Backpressure:**
   * If `seg == nullptr` or full/sealed, lock `rotation_mutex`.
   * Re-check `active_segment`; if still null or full/sealed, seal the current `active_segment` (if any), and acquire a free segment:
     1. `free_segments.try_dequeue(new_seg)`
     2. If empty and `current_write_capacity < max_write_capacity`, allocate a new segment (up to `max_write_capacity`).
     3. If at `max_write_capacity`, increment `stats.write_buffer_full_events` and wait on `free_segment_cv.wait_until(lock, deadline)` (up to 30 seconds). If timed out, set `errno = ETIMEDOUT` and return `LIBCONVEYOR_ERROR`.
   * Initialize `new_seg->file_offset` to `logical_append_pos` (if `O_APPEND`) or `current_file_offset`, push `new_seg` to `pending_segments`, set `active_segment = new_seg`, and publish `fast_active_seg.store(new_seg.get(), std::memory_order_release)`.

### 2.3. Zero-Allocation `RingBuffer` & Read Path
* **`RingBuffer` Enhancements (`include/libconveyor/detail/ring_buffer.h`):**
  * Change `std::unique_ptr<char[]> buffer` to `std::shared_ptr<char[]> buffer` (`std::shared_ptr<char[]>(new char[cap])`).
  * Add `contiguous_writable_bytes() const { return std::min(capacity - size, capacity - head); }`.
  * Add `commit_write(size_t len)` which advances `head = (head + len) % capacity` and `size += len`.
  * Support overwriting writes in `RingBuffer::write` when `len > available_space()` for direct `RingBuffer` unit tests (`test_ring_buffer_wrap_around`), while `readWorkerTask` bounds `n` by `contiguous_writable_bytes()`.
* **`readWorkerTask` Execution:**
  * Loops while `!read_worker_stop_flag && !read_eof_flag`:
    1. Acquires `read_mutex`. If `read_buffer.available_space() == 0`, sets `read_task_running = false` and exits.
    2. Captures `buf_ref = read_buffer.buffer`, `write_idx = read_buffer.head`, `n = std::min(read_chunk_size, read_buffer.contiguous_writable_bytes())`, `read_pos = read_head_in_storage.load()`, and `gen = read_generation`. Sets `pread_in_flight = true`.
    3. Unlocks `read_mutex` and calls `ssize_t bytes_read = ops.pread(handle, buf_ref.get() + write_idx, n, read_pos)`.
    4. Re-locks `read_mutex`, sets `pread_in_flight = false`. If `gen != read_generation`, discards the result and continues.
    5. If `bytes_read > 0`, calls `read_buffer.commit_write(bytes_read)`, advances `read_head_in_storage += bytes_read`, updates `stats.bytes_read += bytes_read`, and notifies `read_cv_consumer`.
    6. If `bytes_read == 0`, sets `read_eof_flag = true`, notifies `read_cv_consumer`, sets `read_task_running = false`, and breaks.
    7. If `bytes_read < 0` (and `errno != EINTR`), records `stats.last_error_code = errno`, notifies `read_cv_consumer`, sets `read_task_running = false`, and breaks.

### 2.4. Read Snoop Consistency & `conveyor_lseek`
* **Snoop Overlay in `conveyor_read`:**
  * After reading available bytes from `read_buffer` for `[read_start_offset, read_start_offset + count)`, acquires `rotation_mutex` briefly to inspect `pending_segments` (in FIFO order) followed by `active_segment`.
  * For each segment, computes overlap between `[read_start_offset, read_start_offset + count)` and `[seg->file_offset, seg->file_offset + seg->committed_bytes.load(std::memory_order_acquire))`.
  * Copies overlapping bytes into `ptr + dest_offset` and updates `total_read = std::max(total_read, (ssize_t)(dest_offset + copy_len))`.
  * Advances `current_file_offset.fetch_add(total_read)`.
* **`conveyor_lseek`:**
  * Resolves target offset:
    * `SEEK_SET`: `offset`
    * `SEEK_CUR`: `current_file_offset.load() + offset`
    * `SEEK_END`: `std::max(ops.lseek(handle, 0, SEEK_END), max_written_offset.load()) + offset`
  * If `new_offset < 0`, sets `errno = EINVAL` and returns `LIBCONVEYOR_ERROR`.
  * Seals `active_segment` under `rotation_mutex` if `active_segment` exists and `active_segment->file_offset + active_segment->reserved_cursor != new_offset`.
  * Under `read_mutex`, increments `read_generation`. If `pread_in_flight` is true, replaces `read_buffer.buffer` with a fresh `std::shared_ptr<char[]>(new char[read_buffer.capacity])` so the in-flight `pread` cannot overwrite the new generation's buffer. Calls `read_buffer.clear()`, sets `read_eof_flag = false`, and sets `read_head_in_storage = new_offset`.

### 2.5. Worker Scheduling & Clean Shutdown
* **`triggerWriteTask`:** Caps `active_write_tasks` per `ConveyorImpl` (default 2, or 1 if sequential backend ordering is desired) and uses a double-check after `active_write_tasks.fetch_sub(1)` in `writeWorkerTask` so if a new item was enqueued just as the worker was exiting, a worker is re-triggered without needing a `100us` sleep.
* **`conveyor_flush` & `~ConveyorImpl`:** Wait on `flush_cv` under `flush_mutex` until `write_queue.size_approx() == 0 && active_write_tasks.load() == 0`, eliminating busy-yield loops.

---

## 3. Error Handling & Edge Cases
* **Sticky Errors:** Any background `pwrite` or `pread` failure sets `stats.last_error_code`. Subsequent `conveyor_write`, `conveyor_read`, and `conveyor_flush` calls check `stats.last_error_code.load(std::memory_order_relaxed)` and fail with `errno = last_error_code` until `conveyor_clear_error(conv)` is called.
* **`conveyor_get_stats`:** Reports `bytes_written`, `bytes_read`, `avg_write_latency_ms`, `avg_read_latency_ms`, `write_buffer_full_events`, and `last_error_code` (preserving `last_error_code` as sticky until `conveyor_clear_error` is called, as required by `test_sticky_error_propagation`).
* **Zero-Copy External Buffers (`conveyor_get_buffer` / `conveyor_submit_buffer`):** External buffers not originating from `free_segments` set `from_pool = false` so `writeWorkerTask` does not push them into `free_segments` after flushing.

---

## 4. Verification & Testing Strategy
1. **Unit & Stress Tests (`ctest`):**
   * `ConveyorBasicTest` (enable all tests including `test_write_larger_than_buffer`, `test_slow_backend_saturation`, `test_destructor_teardown_race`)
   * `ConveyorConsistencyTest` (`SequentialReadRecovery`)
   * `ConveyorStressTest` (`ImmediateReadAfterWrite`, `AppendAndReadNewData`, `LseekInvalidatesSlowRead`, `ReportsAsyncWriteErrors`, `MixedReadFromDiskAndQueue`)
   * `AdaptiveTest` (`WriteTriggeredGrowth`, `ResizeWhileWrapped`, `ReadSequentialGrowth`)
   * `ConveyorMultiThreadTest`, `ConveyorPartialIOTest`, `ConveyorIllegalOpTest`, `ConveyorMultiInstanceTest`, `ModernApiTest`, `CoverageExtensionTest`
2. **Performance Benchmarks:**
   * Run `conveyor_benchmark`, `conveyor_read_benchmark`, `conveyor_mixed_benchmark`, and `conveyor_multi_benchmark` before and after to verify latency and throughput improvements.
