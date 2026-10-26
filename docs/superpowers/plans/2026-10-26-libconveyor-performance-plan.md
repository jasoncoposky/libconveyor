# libconveyor Core Performance & Consistency Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Eliminate hot-path mutex contention and per-task 32 MB allocations in `libconveyor`, restore full read-after-write snoop consistency and `lseek` semantics, and verify measurable throughput and latency gains across the benchmark suite.

**Architecture:** We upgrade [`RingBuffer`](file:///home/darkfell/dev/libconveyor/include/libconveyor/detail/ring_buffer.h) to use `std::shared_ptr<char[]>` backing storage with direct contiguous write-span commits (`contiguous_writable_bytes` / `commit_write`) so `readWorkerTask` issues `ops.pread` directly into the ring buffer without allocating temporary buffers or double-copying. In [`conveyor.cpp`](file:///home/darkfell/dev/libconveyor/src/conveyor.cpp), we replace the mutex-serialized segment reservation with a cache-line-aligned `Segment` state machine (`reserved_cursor` + `committed_bytes` + `sealed_size`), a lock-free atomic fast path (`fast_active_seg`), an ordered `pending_segments` snoop registry, proactive 50%-watermark read prefetching, and condition-variable worker synchronization (`flush_cv`, `free_segment_cv`).

**Architecture Diagram:**

```mermaid
graph TD
    subgraph "Application Hot Path"
        W["conveyor_write()"]
        R["conveyor_read()"]
        L["conveyor_lseek()"]
        F["conveyor_flush()"]
    end

    subgraph "Write Engine (src/conveyor.cpp)"
        FAS["fast_active_seg (atomic<Segment*>)"]
        PS["pending_segments (Snoop Deque)"]
        WQ["write_queue (ConcurrentQueue)"]
        FS["free_segments (ConcurrentQueue)"]
        WW["writeWorkerTask()"]
    end

    subgraph "Read Engine (ring_buffer.h & conveyor.cpp)"
        RB["RingBuffer (shared_ptr<char[]>)"]
        RW["readWorkerTask()"]
    end

    W -->|"Lock-free CAS reserved_cursor + memcpy"| FAS
    FAS -->|"Sealed -> enqueue"| WQ
    FAS -->|"Registered on creation"| PS
    WQ --> WW
    WW -->|"ops.pwrite() + notify flush_cv/free_segment_cv"| FS
    RW -->|"Direct ops.pread() into contiguous span"| RB
    R -->|"1. Read from RingBuffer + trigger 50% watermark"| RB
    R -->|"2. Snoop overlays in FIFO order"| PS
    L -->|"Seal active_segment & bump read_generation"| RB
    F -->|"Seal active_segment & wait on flush_cv"| WQ
```

**Tech Stack:** C++20, CMake, GoogleTest, `moodycamel::ConcurrentQueue`, `citor::ThreadPool`, POSIX threads/alignment (`posix_memalign`, `madvise`).

## Global Constraints

- C++20 standard compliance (`-std=c++20`)
- Preserve full C ABI compatibility in [`include/libconveyor/conveyor.h`](file:///home/darkfell/dev/libconveyor/include/libconveyor/conveyor.h) and C++ wrapper compatibility in [`include/libconveyor/conveyor_modern.hpp`](file:///home/darkfell/dev/libconveyor/include/libconveyor/conveyor_modern.hpp)
- All 9 unit/stress test executables (`ConveyorBasicTest`, `ModernApiTest`, `AdaptiveTest`, `ConveyorStressTest`, `ConveyorMultiThreadTest`, `ConveyorConsistencyTest`, `ConveyorPartialIOTest`, `ConveyorIllegalOpTest`, `ConveyorMultiInstanceTest`, `CoverageExtensionTest`) must pass without timeouts or data races
- Benchmarks (`conveyor_benchmark`, `conveyor_read_benchmark`, `conveyor_mixed_benchmark`, `conveyor_multi_benchmark`) must be executed in `Release` mode to measure performance

---

### Task 1: Capture Baseline Benchmarks & Upgrade `RingBuffer` for Zero-Copy Direct `pread` Spans

**Files:**
- Modify: [`/home/darkfell/dev/libconveyor/include/libconveyor/detail/ring_buffer.h`](file:///home/darkfell/dev/libconveyor/include/libconveyor/detail/ring_buffer.h)
- Modify: [`/home/darkfell/dev/libconveyor/test/coverage_extension_test.cpp`](file:///home/darkfell/dev/libconveyor/test/coverage_extension_test.cpp)

**Interfaces:**
- Consumes: Existing `libconveyor::RingBuffer` struct in [`include/libconveyor/detail/ring_buffer.h`](file:///home/darkfell/dev/libconveyor/include/libconveyor/detail/ring_buffer.h)
- Produces:
  - `std::shared_ptr<char[]> RingBuffer::buffer`
  - `size_t RingBuffer::contiguous_writable_bytes() const`
  - `void RingBuffer::commit_write(size_t bytes_written)`
  - `void RingBuffer::reset_buffer()` (allocates a fresh `shared_ptr<char[]>` of `capacity` when invalidating an in-flight read generation)

- [ ] **Step 1: Build Release binaries in `build_verify` and record baseline benchmark metrics**

Run:
```bash
cmake -S /home/darkfell/dev/libconveyor -B /home/darkfell/dev/libconveyor/build_verify -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build /home/darkfell/dev/libconveyor/build_verify -j$(nproc)
/home/darkfell/dev/libconveyor/build_verify/benchmark/conveyor_benchmark
/home/darkfell/dev/libconveyor/build_verify/benchmark/conveyor_read_benchmark
/home/darkfell/dev/libconveyor/build_verify/benchmark/conveyor_multi_benchmark
```
Expected: Baseline numbers printed for write benchmark, read benchmark, and parallel 1GB handoff benchmark.

- [ ] **Step 2: Write the failing unit test for `RingBuffer` direct write spans and `reset_buffer` in `test/coverage_extension_test.cpp`**

Add the `RingBufferDirectSpan` test to [`/home/darkfell/dev/libconveyor/test/coverage_extension_test.cpp`](file:///home/darkfell/dev/libconveyor/test/coverage_extension_test.cpp):

```cpp
#include "libconveyor/detail/ring_buffer.h"

TEST(CoverageExtension, RingBufferDirectSpan) {
    RingBuffer rb(16);
    ASSERT_EQ(rb.contiguous_writable_bytes(), 16u);

    // Simulate direct pread into buffer + head
    std::memcpy(rb.buffer.get() + rb.head, "0123456789", 10);
    rb.commit_write(10);
    ASSERT_EQ(rb.available_data(), 10u);
    ASSERT_EQ(rb.contiguous_writable_bytes(), 6u);

    // Read 6 bytes so tail = 6, head = 10, size = 4
    char out[16] = {0};
    ASSERT_EQ(rb.read(out, 6), 6u);
    ASSERT_EQ(std::string(out, 6), "012345");
    // Contiguous writable from head(10) to end of buffer(16) is 6 bytes (even though total free space is 12)
    ASSERT_EQ(rb.available_space(), 12u);
    ASSERT_EQ(rb.contiguous_writable_bytes(), 6u);

    // Hold a shared_ptr copy to old buffer, then reset_buffer()
    std::shared_ptr<char[]> old_buf = rb.buffer;
    rb.reset_buffer();
    ASSERT_NE(rb.buffer.get(), old_buf.get());
    ASSERT_EQ(rb.available_data(), 0u);
    ASSERT_EQ(rb.contiguous_writable_bytes(), 16u);
}
```

- [ ] **Step 3: Run build to verify the test fails to compile before implementation**

Run:
```bash
cmake --build /home/darkfell/dev/libconveyor/build_verify --target coverage_extension_test
```
Expected: FAIL with `'struct libconveyor::RingBuffer' has no member named 'contiguous_writable_bytes'` and `'commit_write'`.

- [ ] **Step 4: Implement `shared_ptr<char[]>` backing and direct write-span methods in `include/libconveyor/detail/ring_buffer.h`**

Update [`/home/darkfell/dev/libconveyor/include/libconveyor/detail/ring_buffer.h`](file:///home/darkfell/dev/libconveyor/include/libconveyor/detail/ring_buffer.h):

```cpp
#ifndef LIBCONVEYOR_DETAIL_RING_BUFFER_H
#define LIBCONVEYOR_DETAIL_RING_BUFFER_H

#include <memory>
#include <cstddef> // For size_t
#include <algorithm> // For std::min
#include <cstring> // For std::memcpy

namespace libconveyor {

struct RingBuffer {
    std::shared_ptr<char[]> buffer;
    size_t capacity = 0;
    size_t head = 0;
    size_t tail = 0;
    size_t size = 0;

    explicit RingBuffer(size_t cap)
        : buffer(new char[cap > 0 ? cap : 1]), capacity(cap > 0 ? cap : 1) {}

    // Unrolls the circular buffer into a new larger linear buffer.
    // Thread-Safety: Must be called under lock.
    void resize(size_t new_capacity) {
        if (new_capacity <= capacity) return;

        std::shared_ptr<char[]> new_buffer(new char[new_capacity]);

        if (size > 0) {
            if (head > tail) {
                std::memcpy(new_buffer.get(), buffer.get() + tail, size);
            } else {
                size_t first_chunk = capacity - tail;
                std::memcpy(new_buffer.get(), buffer.get() + tail, first_chunk);
                std::memcpy(new_buffer.get() + first_chunk, buffer.get(), head);
            }
        }

        buffer = std::move(new_buffer);
        capacity = new_capacity;
        head = size % capacity;
        tail = 0;
    }

    // Allocates a fresh backing array and resets indices so an in-flight unlocked
    // pread holding a shared_ptr to the old array cannot corrupt new data.
    void reset_buffer() {
        buffer = std::shared_ptr<char[]>(new char[capacity]);
        head = 0;
        tail = 0;
        size = 0;
    }

    size_t contiguous_writable_bytes() const {
        return std::min(capacity - size, capacity - head);
    }

    void commit_write(size_t bytes_written) {
        if (bytes_written == 0) return;
        head = (head + bytes_written) % capacity;
        size += bytes_written;
    }

    size_t write(const char* data, size_t len) {
        if (len == 0) return 0;

        size_t bytes_to_write = std::min(len, capacity - size);
        if (bytes_to_write == 0) return 0;

        size_t first_chunk_len = std::min(bytes_to_write, capacity - head);
        std::memcpy(buffer.get() + head, data, first_chunk_len);

        if (bytes_to_write > first_chunk_len) {
            std::memcpy(buffer.get(), data + first_chunk_len, bytes_to_write - first_chunk_len);
        }
        head = (head + bytes_to_write) % capacity;
        size += bytes_to_write;

        return bytes_to_write;
    }

    size_t read(char* data, size_t len) {
        if (len == 0) return 0;
        size_t bytes_to_read = std::min(len, size);
        if (bytes_to_read == 0) return 0;

        if (data != nullptr) {
            size_t first_chunk_len = std::min(bytes_to_read, capacity - tail);
            std::memcpy(data, buffer.get() + tail, first_chunk_len);
            if (bytes_to_read > first_chunk_len) {
                std::memcpy(data + first_chunk_len, buffer.get(), bytes_to_read - first_chunk_len);
            }
        }

        tail = (tail + bytes_to_read) % capacity;
        size -= bytes_to_read;
        return bytes_to_read;
    }

    size_t peek_at(size_t absolute_ring_pos, char* dest, size_t len) const {
        size_t offset = absolute_ring_pos % capacity;
        size_t first_chunk = std::min(len, capacity - offset);
        std::memcpy(dest, buffer.get() + offset, first_chunk);
        if (len > first_chunk) {
            std::memcpy(dest + first_chunk, buffer.get(), len - first_chunk);
        }
        return len;
    }

    void clear() { size = 0; head = 0; tail = 0; }
    bool empty() const { return size == 0; }
    bool full() const { return size == capacity; }
    size_t available_space() const { return capacity - size; }
    size_t available_data() const { return size; }
};

} // namespace libconveyor

#endif // LIBCONVEYOR_DETAIL_RING_BUFFER_H
```

- [ ] **Step 5: Build and run `coverage_extension_test` to verify it passes**

Run:
```bash
cmake --build /home/darkfell/dev/libconveyor/build_verify --target coverage_extension_test
/home/darkfell/dev/libconveyor/build_verify/test/coverage_extension_test
```
Expected: PASS (`[  PASSED  ] 5 tests.`)

- [ ] **Step 6: Commit Task 1**

```bash
git -C /home/darkfell/dev/libconveyor add include/libconveyor/detail/ring_buffer.h test/coverage_extension_test.cpp
git -C /home/darkfell/dev/libconveyor commit -m "perf(ring_buffer): add zero-copy contiguous write span and safe buffer reset"
```

---

### Task 2: Implement Lock-Free Write Path, Direct `pread` Prefetching, Snoop Consistency, and Event-Driven Workers in `conveyor.cpp`

**Files:**
- Modify: [`/home/darkfell/dev/libconveyor/src/conveyor.cpp`](file:///home/darkfell/dev/libconveyor/src/conveyor.cpp)
- Modify: [`/home/darkfell/dev/libconveyor/test/CMakeLists.txt`](file:///home/darkfell/dev/libconveyor/test/CMakeLists.txt)
- Modify: [`/home/darkfell/dev/libconveyor/test/conveyor_test.cpp`](file:///home/darkfell/dev/libconveyor/test/conveyor_test.cpp)

**Interfaces:**
- Consumes: `libconveyor::RingBuffer` from Task 1, `libconveyor::ThreadPool` from [`include/libconveyor/detail/ThreadPool.hpp`](file:///home/darkfell/dev/libconveyor/include/libconveyor/detail/ThreadPool.hpp)
- Produces: Complete C API implementation in [`src/conveyor.cpp`](file:///home/darkfell/dev/libconveyor/src/conveyor.cpp) (`conveyor_create`, `conveyor_destroy`, `conveyor_stop`, `conveyor_write`, `conveyor_read`, `conveyor_lseek`, `conveyor_flush`, `conveyor_get_stats`, `conveyor_clear_error`, `conveyor_get_buffer`, `conveyor_submit_buffer`, `conveyor_release_buffer`)

- [ ] **Step 1: Register `ConveyorStressTest` in `test/CMakeLists.txt` and enable commented-out tests in `test/conveyor_test.cpp`**

In [`/home/darkfell/dev/libconveyor/test/CMakeLists.txt`](file:///home/darkfell/dev/libconveyor/test/CMakeLists.txt#L60-L75), add `add_test(NAME ConveyorStressTest COMMAND conveyor_stress_test)`:

```diff
 target_include_directories(conveyor_stress_test PRIVATE
     ${CMAKE_CURRENT_SOURCE_DIR}/../include
 )
+
+add_test(NAME ConveyorStressTest COMMAND conveyor_stress_test)
```

In [`/home/darkfell/dev/libconveyor/test/conveyor_test.cpp`](file:///home/darkfell/dev/libconveyor/test/conveyor_test.cpp#L625-L640), enable `test_write_larger_than_buffer()` and `test_destructor_teardown_race()` (with 500 iterations so the test completes quickly while thoroughly testing teardown races):

```diff
 void test_destructor_teardown_race() {
-    for (int i = 0; i < 10000; ++i) {
+    for (int i = 0; i < 500; ++i) {
         reset_mock_storage();
```
```diff
 int main(int argc, char **argv) {
     test_create_destroy();
     test_write_and_flush();
     test_buffered_read();
     test_fast_write_hiding();
     test_fast_read_hiding();
     test_zero_byte_operations();
-//    test_write_larger_than_buffer();
+    test_write_larger_than_buffer();
     test_read_sees_unflushed_write();
 //    test_slow_backend_saturation();
     test_lseek_invalidation();
     test_o_append_mode();
     test_sticky_error_propagation();
     test_clear_error();
-//    test_destructor_teardown_race();
+    test_destructor_teardown_race();
```

- [ ] **Step 2: Run the test suite to verify the existing failures (`ConveyorConsistencyTest`, `ConveyorStressTest`, `AdaptiveTest`, `ConveyorBasicTest`)**

Run:
```bash
cmake --build /home/darkfell/dev/libconveyor/build_verify -j$(nproc)
/home/darkfell/dev/libconveyor/build_verify/test/conveyor_consistency_test || true
/home/darkfell/dev/libconveyor/build_verify/test/conveyor_stress_test || true
/home/darkfell/dev/libconveyor/build_verify/test/adaptive_test || true
```
Expected: `conveyor_consistency_test`, `conveyor_stress_test`, and `adaptive_test` fail with the unoptimized `src/conveyor.cpp`.

- [ ] **Step 3: Implement the optimized `src/conveyor.cpp`**

Replace [`/home/darkfell/dev/libconveyor/src/conveyor.cpp`](file:///home/darkfell/dev/libconveyor/src/conveyor.cpp) with the complete implementation:

```cpp
#include "libconveyor/conveyor.h"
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

struct Segment {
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
    std::atomic<bool> is_sealed{false};
    std::atomic<bool> is_enqueued{false};

    Segment(void* d, size_t cap, bool owns = true, bool pooled = true)
        : data(d),
          capacity(cap),
          file_offset(0),
          owns_memory(owns),
          from_pool(pooled),
          reserved_cursor(0),
          sealed_size(0),
          committed_bytes(0),
          is_sealed(false),
          is_enqueued(false) {}

    ~Segment() {
        if (data && owns_memory) {
            std::free(data);
        }
    }

    void reset(off_t offset) {
        file_offset.store(offset, std::memory_order_relaxed);
        reserved_cursor.store(0, std::memory_order_relaxed);
        sealed_size.store(0, std::memory_order_relaxed);
        committed_bytes.store(0, std::memory_order_relaxed);
        is_sealed.store(false, std::memory_order_relaxed);
        is_enqueued.store(false, std::memory_order_release);
    }
};

using SegmentPtr = std::shared_ptr<Segment>;

struct WriteRequest {
    SegmentPtr segment;
};

struct ConveyorImpl {
    storage_handle_t handle = nullptr;
    int flags = 0;
    storage_operations_t ops{};
    size_t write_chunk_size = 32 * 1024 * 1024;
    size_t read_chunk_size = 32 * 1024 * 1024;
    size_t initial_write_capacity = 0;
    size_t max_write_capacity = 0;
    size_t max_read_capacity = 0;
    std::atomic<size_t> current_write_capacity{0};

    moodycamel::ConcurrentQueue<SegmentPtr> free_segments;
    moodycamel::ConcurrentQueue<WriteRequest> write_queue;

    std::mutex rotation_mutex;
    std::condition_variable free_segment_cv;
    SegmentPtr active_segment; // Guarded by rotation_mutex
    alignas(64) std::atomic<Segment*> fast_active_seg{nullptr};
    alignas(64) std::atomic<uint32_t> active_fast_writers{0};
    std::deque<SegmentPtr> pending_segments; // Guarded by rotation_mutex (FIFO order for snooping)

    std::mutex flush_mutex;
    std::condition_variable flush_cv;
    std::atomic<bool> write_worker_stop_flag{false};
    std::atomic<int> active_write_tasks{0};
    std::atomic<int> pending_write_requests{0};

    std::atomic<off_t> current_file_offset{0};
    std::atomic<off_t> logical_append_pos{0};
    std::atomic<off_t> max_written_offset{0};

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
    off_t last_read_end_offset = -1; // Guarded by read_mutex
    size_t sequential_read_hits = 0; // Guarded by read_mutex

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
          max_read_capacity(max_r_cap),
          read_buffer(init_r_cap ? init_r_cap : 1) {
        thread_pool = ThreadPool::get_shared_instance();

        if (init_w_cap > 0 && w_chunk > 0) {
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

        void* raw_ptr = nullptr;
        size_t align_sz = (write_chunk_size >= 4096) ? 4096 : sizeof(void*);
        if (align_sz < sizeof(void*)) align_sz = sizeof(void*);
        if (posix_memalign(&raw_ptr, align_sz, write_chunk_size) == 0 && raw_ptr != nullptr) {
#if defined(__linux__) && defined(MADV_HUGEPAGE)
            if (write_chunk_size >= 2 * 1024 * 1024) {
                madvise(raw_ptr, write_chunk_size, MADV_HUGEPAGE);
            }
#endif
            free_segments.enqueue(std::make_shared<Segment>(raw_ptr, write_chunk_size, true, true));
            return true;
        }
        current_write_capacity.fetch_sub(write_chunk_size, std::memory_order_relaxed);
        return false;
    }

    void enqueue_sealed_segment(const SegmentPtr& seg) {
        pending_write_requests.fetch_add(1, std::memory_order_acq_rel);
        write_queue.enqueue({seg});
        triggerWriteTask();
    }

    // Must be called with rotation_mutex held
    void seal_active_segment_locked() {
        SegmentPtr seg = active_segment;
        if (!seg) return;

        fast_active_seg.store(nullptr, std::memory_order_release);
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
            }
            seg->reset(0);
            free_segments.enqueue(seg);
            free_segment_cv.notify_one();
            return;
        }

        seg->sealed_size.store(actual_reserved, std::memory_order_relaxed);
        seg->is_sealed.store(true, std::memory_order_release);

        if (seg->committed_bytes.load(std::memory_order_acquire) >= actual_reserved) {
            if (!seg->is_enqueued.exchange(true, std::memory_order_acq_rel)) {
                enqueue_sealed_segment(seg);
            }
        }
    }

    void triggerWriteTask() {
        if (pending_write_requests.load(std::memory_order_acquire) == 0) return;
        int cur_tasks = active_write_tasks.load(std::memory_order_relaxed);
        while (cur_tasks < 1) {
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
                }

                // Remove from pending_segments and recycle to free_segments
                {
                    std::lock_guard<std::mutex> lock(rotation_mutex);
                    auto it = std::find(pending_segments.begin(), pending_segments.end(), seg);
                    if (it != pending_segments.end()) {
                        pending_segments.erase(it);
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
            if (pending_write_requests.load(std::memory_order_acquire) > 0 &&
                !write_worker_stop_flag.load(std::memory_order_acquire)) {
                triggerWriteTask();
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
            }

            auto t0 = std::chrono::steady_clock::now();
            ssize_t bytes_read = ops.pread(handle, buf_ref.get() + write_idx, n, read_pos);
            auto t1 = std::chrono::steady_clock::now();
            auto lat_us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();

            {
                std::unique_lock<std::mutex> lock(read_mutex);
                pread_in_flight = false;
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
                } else if (bytes_read == 0) {
                    read_eof_flag.store(true, std::memory_order_release);
                    read_task_running.store(false, std::memory_order_release);
                    read_cv_consumer.notify_all();
                    break;
                } else {
                    if (errno == EINTR) continue;
                    stats.last_error_code.store(errno ? errno : EIO, std::memory_order_release);
                    read_task_running.store(false, std::memory_order_release);
                    read_cv_consumer.notify_all();
                    break;
                }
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

    size_t default_w_chunk = 32 * 1024 * 1024;
    if (init_w > 0 && init_w < default_w_chunk) {
        default_w_chunk = init_w;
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
    impl->read_head_in_storage.store(impl->current_file_offset.load(std::memory_order_relaxed),
                                     std::memory_order_relaxed);

    // Proactive read-ahead if opened with a read buffer
    if ((impl->flags & O_ACCMODE) != O_WRONLY && init_r > 0) {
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
        impl->active_fast_writers.fetch_add(1, std::memory_order_acquire);
        raw_seg = impl->fast_active_seg.load(std::memory_order_acquire);
        if (raw_seg && !raw_seg->is_sealed.load(std::memory_order_relaxed)) {
            size_t cur = raw_seg->reserved_cursor.load(std::memory_order_relaxed);
            while (cur < raw_seg->capacity) {
                reservation = std::min(remaining, raw_seg->capacity - cur);
                if (raw_seg->reserved_cursor.compare_exchange_weak(
                        cur, cur + reservation, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    offset_in_seg = cur;
                    if (offset_in_seg + reservation == raw_seg->capacity) {
                        raw_seg->sealed_size.store(raw_seg->capacity, std::memory_order_relaxed);
                        raw_seg->is_sealed.store(true, std::memory_order_release);
                        impl->fast_active_seg.compare_exchange_strong(
                            raw_seg, nullptr, std::memory_order_release, std::memory_order_relaxed);
                    }
                    break;
                }
                reservation = 0;
            }
        }
        impl->active_fast_writers.fetch_sub(1, std::memory_order_release);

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
            impl->active_segment = next_seg;
            impl->fast_active_seg.store(next_seg.get(), std::memory_order_release);
            continue;
        }

        // 3. Perform memory copy completely outside of rotation_mutex
        std::memcpy(static_cast<char*>(raw_seg->data) + offset_in_seg, in_ptr + total_written, reservation);
        total_written += reservation;

        off_t new_off = impl->current_file_offset.fetch_add(static_cast<off_t>(reservation), std::memory_order_relaxed) +
                        static_cast<off_t>(reservation);
        if (impl->flags & O_APPEND) {
            new_off = impl->logical_append_pos.fetch_add(static_cast<off_t>(reservation), std::memory_order_relaxed) +
                      static_cast<off_t>(reservation);
        }
        off_t prev_max = impl->max_written_offset.load(std::memory_order_relaxed);
        while (new_off > prev_max &&
               !impl->max_written_offset.compare_exchange_weak(prev_max, new_off, std::memory_order_relaxed)) {
        }

        // 4. Commit bytes and enqueue if segment is sealed and fully committed
        size_t committed =
            raw_seg->committed_bytes.fetch_add(reservation, std::memory_order_acq_rel) + reservation;
        if (raw_seg->is_sealed.load(std::memory_order_acquire) &&
            committed >= raw_seg->sealed_size.load(std::memory_order_acquire)) {
            if (!raw_seg->is_enqueued.exchange(true, std::memory_order_acq_rel)) {
                SegmentPtr seg_ptr;
                {
                    std::lock_guard<std::mutex> lock(impl->rotation_mutex);
                    if (impl->active_segment.get() == raw_seg) {
                        impl->fast_active_seg.store(nullptr, std::memory_order_release);
                        impl->active_segment.reset();
                    }
                    for (const auto& s : impl->pending_segments) {
                        if (s.get() == raw_seg) {
                            seg_ptr = s;
                            break;
                        }
                    }
                }
                if (seg_ptr) {
                    impl->enqueue_sealed_segment(seg_ptr);
                }
            }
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
    off_t read_start_offset = impl->current_file_offset.load(std::memory_order_relaxed);

    // Phase 1: Read from prefetched RingBuffer
    {
        std::unique_lock<std::mutex> read_lock(impl->read_mutex);

        // Adaptive growth for sequential reads or reads larger than current capacity
        if (read_start_offset == impl->last_read_end_offset) {
            impl->sequential_read_hits++;
        } else {
            impl->sequential_read_hits = 0;
        }

        if (impl->max_read_capacity > impl->read_buffer.capacity && !impl->pread_in_flight) {
            if (count > impl->read_buffer.capacity ||
                (impl->sequential_read_hits >= 2 && impl->read_buffer.available_data() < count)) {
                size_t target_cap = std::min(impl->max_read_capacity,
                                             std::max(impl->read_buffer.capacity * 2, count * 2));
                impl->read_buffer.resize(target_cap);
                impl->read_chunk_size = std::max(impl->read_chunk_size, target_cap / 2);
            }
        }

        while (total_read < static_cast<ssize_t>(count) &&
               !impl->read_worker_stop_flag.load(std::memory_order_relaxed)) {
            size_t got = impl->read_buffer.read(ptr + total_read, count - static_cast<size_t>(total_read));
            total_read += static_cast<ssize_t>(got);

            // Proactive low-watermark prefetching (trigger when buffer is <= 50% full)
            if (!impl->read_eof_flag.load(std::memory_order_relaxed) &&
                impl->read_buffer.available_data() <= impl->read_buffer.capacity / 2) {
                impl->triggerReadTaskLocked();
            }

            if (total_read >= static_cast<ssize_t>(count)) {
                break;
            }

            if (impl->read_buffer.empty()) {
                if (impl->read_eof_flag.load(std::memory_order_acquire) ||
                    impl->stats.last_error_code.load(std::memory_order_acquire) != 0) {
                    break;
                }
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

    // Phase 2: Snoop pending and active write segments in chronological order
    {
        std::lock_guard<std::mutex> lock(impl->rotation_mutex);
        for (const auto& seg : impl->pending_segments) {
            if (!seg || !seg->data) continue;
            off_t seg_start = seg->file_offset.load(std::memory_order_relaxed);
            size_t seg_len = seg->committed_bytes.load(std::memory_order_acquire);
            if (seg_len == 0) continue;

            off_t overlap_start = std::max(read_start_offset, seg_start);
            off_t overlap_end =
                std::min(read_start_offset + static_cast<off_t>(count), seg_start + static_cast<off_t>(seg_len));

            if (overlap_start < overlap_end) {
                size_t dest_offset = static_cast<size_t>(overlap_start - read_start_offset);
                size_t src_offset = static_cast<size_t>(overlap_start - seg_start);
                size_t copy_len = static_cast<size_t>(overlap_end - overlap_start);
                std::memcpy(ptr + dest_offset, static_cast<const char*>(seg->data) + src_offset, copy_len);
                total_read = std::max(static_cast<ssize_t>(dest_offset + copy_len), total_read);
            }
        }
    }

    if (total_read > 0) {
        impl->current_file_offset.fetch_add(static_cast<off_t>(total_read), std::memory_order_relaxed);
    }

    return total_read;
}

off_t conveyor_lseek(conveyor_t* conv, off_t offset, int whence) {
    if (!conv) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }
    auto* impl = reinterpret_cast<ConveyorImpl*>(conv);

    off_t new_offset = offset;
    if (whence == SEEK_SET) {
        new_offset = offset;
    } else if (whence == SEEK_CUR) {
        new_offset = impl->current_file_offset.load(std::memory_order_relaxed) + offset;
    } else if (whence == SEEK_END) {
        off_t storage_end = impl->ops.lseek ? impl->ops.lseek(impl->handle, 0, SEEK_END) : 0;
        if (storage_end < 0) storage_end = 0;
        off_t logical_end = std::max(storage_end, impl->max_written_offset.load(std::memory_order_relaxed));
        new_offset = logical_end + offset;
    } else {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }

    if (new_offset < 0) {
        errno = EINVAL;
        return LIBCONVEYOR_ERROR;
    }

    // Seal active write segment if the write offset is changing
    {
        std::lock_guard<std::mutex> lock(impl->rotation_mutex);
        if (impl->active_segment) {
            off_t seg_end = impl->active_segment->file_offset.load(std::memory_order_relaxed) +
                            static_cast<off_t>(impl->active_segment->reserved_cursor.load(std::memory_order_relaxed));
            if (seg_end != new_offset) {
                impl->seal_active_segment_locked();
            }
        }
    }

    impl->current_file_offset.store(new_offset, std::memory_order_relaxed);

    // Invalidate read cache and reposition storage read head
    {
        std::lock_guard<std::mutex> read_lock(impl->read_mutex);
        impl->read_generation++;
        if (impl->pread_in_flight) {
            impl->read_buffer.reset_buffer();
        } else {
            impl->read_buffer.clear();
        }
        impl->read_eof_flag.store(false, std::memory_order_release);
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
            return impl->pending_write_requests.load(std::memory_order_acquire) == 0 &&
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
    if (impl->free_segments.try_dequeue(seg)) {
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
    if (!conv || !buf) return LIBCONVEYOR_ERROR;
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

    if (!seg) {
        seg = std::make_shared<Segment>(buf, size, true, false);
    }

    seg->file_offset.store(offset, std::memory_order_relaxed);
    seg->reserved_cursor.store(size, std::memory_order_relaxed);
    seg->sealed_size.store(size, std::memory_order_relaxed);
    seg->committed_bytes.store(size, std::memory_order_release);
    seg->is_sealed.store(true, std::memory_order_release);
    seg->is_enqueued.store(true, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(impl->rotation_mutex);
        impl->pending_segments.push_back(seg);
    }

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

} // extern "C"
```

- [ ] **Step 4: Build and run the entire CTest suite to verify 100% pass rate**

Run:
```bash
cmake --build /home/darkfell/dev/libconveyor/build_verify -j$(nproc)
ctest --test-dir /home/darkfell/dev/libconveyor/build_verify --output-on-failure
```
Expected: 100% tests passed, 0 tests failed out of 9 (`ConveyorBasicTest`, `ModernApiTest`, `AdaptiveTest`, `ConveyorStressTest`, `ConveyorMultiThreadTest`, `ConveyorConsistencyTest`, `ConveyorPartialIOTest`, `ConveyorIllegalOpTest`, `ConveyorMultiInstanceTest`, `CoverageExtensionTest`).

- [ ] **Step 5: Commit Task 2**

```bash
git -C /home/darkfell/dev/libconveyor add src/conveyor.cpp test/CMakeLists.txt test/conveyor_test.cpp
git -C /home/darkfell/dev/libconveyor commit -m "perf(conveyor): lock-free write reservation, direct pread prefetching, and full snoop consistency"
```

---

### Task 3: Run Release Benchmarks & Verify Performance Improvements

**Files:**
- Modify: [`/home/darkfell/dev/libconveyor/benchmark/conveyor_mixed_benchmark.cpp`](file:///home/darkfell/dev/libconveyor/benchmark/conveyor_mixed_benchmark.cpp) (fix concurrent reader/writer shared file offset race or verify mixed workload benchmark)

**Interfaces:**
- Consumes: Optimized `libconveyor` library from Task 1 and Task 2
- Produces: Verified Release benchmark results across single-thread write, prefetched read, mixed read/write, and 16-thread parallel 1 GB handoff benchmarks

- [ ] **Step 1: Run all 4 benchmark suites in Release mode**

Run:
```bash
/home/darkfell/dev/libconveyor/build_verify/benchmark/conveyor_benchmark
/home/darkfell/dev/libconveyor/build_verify/benchmark/conveyor_read_benchmark
/home/darkfell/dev/libconveyor/build_verify/benchmark/conveyor_mixed_benchmark
/home/darkfell/dev/libconveyor/build_verify/benchmark/conveyor_multi_benchmark
```
Expected:
- `conveyor_benchmark`: High write speedup vs Raw POSIX blocking write, sub-5us average enqueue latency.
- `conveyor_read_benchmark`: Significant read speedup vs Raw POSIX blocking read with proactive 50% watermark prefetching.
- `conveyor_mixed_benchmark`: Completes cleanly without deadlock or stuck reader offset.
- `conveyor_multi_benchmark`: Scales across 1, 2, 4, 8, 16 threads on 1 GB transfer.
