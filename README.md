<p align="center">
  <img src="assets/libconveyor_logo.jpg" alt="libconveyor Logo" width="500"/>
</p>

# libconveyor: High-Performance Zero-Copy I/O Buffering Library

[![License](https://img.shields.io/badge/License-BSD_3--Clause-blue.svg)](https://opensource.org/licenses/BSD-3-Clause)

`libconveyor` is a cross-platform C11/C++20 library designed to accelerate I/O operations with a **zero-copy, zero-latency**, asynchronous, and adaptive buffering layer between applications and underlying storage backends.

## Key Features

- **Extreme Handoff (>3,000x Speedup)**: Decouples application threads from high-latency storage backends with sub-microsecond write handoff and multi-gigabyte/s throughput.
- **Zero-Copy Pinned Read Views (`conveyor_read_peek` / `v2::ReadView`)**: Exposes contiguous `std::span<const uint8_t>` slices directly from prefetched read segments (or unflushed write segments) with refcount pinning and automatic RAII unpinning — ideal for zero-copy HTTP streaming, in-place hashing/decompression (BLAKE3, Snappy, RS), and VFS/FUSE paths.
- **Zero-Copy Write Segment Pool (`conveyor_get_buffer` / `conveyor_submit_buffer`)**: Direct ownership handoff of pre-allocated, 4 KiB-aligned memory segments with on-demand pool growth.
- **Multi-Worker Parallel Read-Ahead (`ReadPipeline`)**: FIFO queue of pooled read segments supporting up to 4 concurrent in-flight `pread` workers, zero-copy resizing (no ring unroll `memcpy`), and in-window `lseek` preservation.
- **Kalman BDP Adaptive Sizing (`KalmanBdpController`)**: Models smoothed throughput, rate-of-change, and backend I/O latency to estimate the Bandwidth-Delay Product and dynamically scale read buffers across power-of-2 size buckets with hysteresis.
- **Lock-Free Atomic Write Reservation (`WritePipeline`)**: Cache-line-aligned atomic cursors allow multiple threads to reserve slices and copy in parallel outside mutexes, with a lock-free snoop bypass when no writes are pending.
- **Unified Lock-Sharded `BufferPool`**: Shared power-of-2 slab pool (64 KiB–128 MiB buckets with per-bucket mutexes, plus exact-size fallback and parallel page pre-faulting) serving both read and write segments.
- **Lock-Free Persistent `ThreadPool`**: Backed by `moodycamel::ConcurrentQueue` for zero-mutex task dispatch and stack-packed `parallel_for` execution.
- **Strict C11 & Modern C++20 APIs**: Valid C11 public header ([conveyor.h](include/libconveyor/conveyor.h)) plus an ergonomic RAII C++20 wrapper ([conveyor_modern.hpp](include/libconveyor/conveyor_modern.hpp)).

## Performance & Scalability (Verified Release Build)

The metrics below were measured on a Release build (`-O3`) running solo sequential benchmarks against simulated backend latency (100 µs–2 ms):

| Metric | Raw POSIX (Blocking) | **libconveyor** (Async) | Speedup |
| :--- | :--- | :--- | :--- |
| **Write Latency (Avg, 4 KB blocks @ 2 ms)** | 2,621.96 µs | **0.77 µs** (P99: 1.17 µs) | **~3,405x** |
| **Write Handoff Throughput (10 MB / 4 KB @ 2 ms)** | 1.49 MB/s | **4,761.19 MB/s** (`2.10 ms`) | **3,196.1x** |
| **Read Latency (Avg, 4 KB blocks @ 2 ms)** | 2,107.00 µs | **2.99 µs** | **~705x** |
| **Parallel Read-Ahead Throughput (10 MB / 4 KB @ 2 ms)** | 1.85 MB/s | **1,276.42 MB/s** (`7.83 ms`) | **688.5x** |
| **Mixed Workload (5 MB Write + 5 MB Read @ 100 µs)** | - | **3,929.82 MB/s** (`2.54 ms`) | - |
| **Pure Multi-Thread 1 GB Handoff (8 Threads, No-Op Backend)** | - | **27,666.80 MB/s** (`0.037 s`) | **7.11x vs 1T** |
| **Parallel 1 GB Write + Disk Flush (1–16 Threads @ 1 ms)** | - | **~700–1,140 MB/s** *(OS page-cache bound)* | - |

*Benchmarks: `conveyor_benchmark`, `conveyor_read_benchmark`, `conveyor_mixed_benchmark`, `conveyor_multi_benchmark`.*

## Architecture

`ConveyorImpl` is structured as a thin facade composing focused, testable internal pipelines:

1. **`WritePipeline` ([write_pipeline.hpp](include/libconveyor/detail/write_pipeline.hpp))**: Lock-free fast-path atomic reservation (`Segment`), cache-line-aligned cursors, FIFO snoop registry, condition-variable idle auto-flush, and multi-worker parallel `pwrite` flushing (up to 16 workers for large chunks).
2. **`ReadPipeline` ([read_pipeline.hpp](include/libconveyor/detail/read_pipeline.hpp))**: Multi-worker parallel `pread` prefetching over pooled `ReadSegment`s, `KalmanBdpController` adaptive sizing, gap-free short-read/EOF handling, and in-window `lseek` cursor advancement.
3. **`BufferPool` ([buffer_pool.hpp](include/libconveyor/detail/buffer_pool.hpp))**: Lock-sharded aligned slab allocator with parallel pre-faulting (`>= 1 MiB`) shared across read segments, write segments, and external zero-copy buffers.
4. **`Telemetry` ([telemetry.hpp](include/libconveyor/detail/telemetry.hpp))**: Lock-free atomic window counters and persistent sticky error propagation (`conveyor_get_last_error` / `conveyor_clear_error`).

## Test Rigor

- **10/10 CTest Suites Passing**: Covers basic I/O, `O_RDWR` snoop consistency, in-window/no-op `lseek` preservation, partial I/O & short reads, illegal operations, multi-instance isolation, multi-threaded concurrent read/write stress, adaptive scaling, and zero-copy `ReadView` streaming/pinning.
- **C11 Header Verification**: `conveyor.h` is verified with `gcc -x c -std=c11 -fsyntax-only`.

## Installation & Usage

### 1. Build & Test
```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
cmake --build . -j$(nproc)
ctest --output-on-failure
```

### 2. Zero-Copy Pinned Read View (C++20)
```cpp
#include "libconveyor/conveyor_modern.hpp"

libconveyor::v2::Config cfg;
cfg.handle = handle;
cfg.ops = ops;
cfg.open_flags = O_RDONLY;
cfg.read_capacity = 256 * 1024;
cfg.max_read_capacity = 16 * 1024 * 1024; // Enables Kalman BDP scaling

auto conv = std::move(libconveyor::v2::Conveyor::create(cfg).value());
while (true) {
    auto view = std::move(conv.peek(256 * 1024).value());
    if (view.empty()) break; // EOF

    std::span<const uint8_t> chunk = view.span();
    // Hash, decode, or stream `chunk` directly with zero intermediate copy...
    view.consume_all(); // Unpins segment and advances cursor
}
```

### 3. Zero-Copy Write Segment Pool (C API)
```c
#include "libconveyor/conveyor.h"

size_t size = 0;
void* buf = conveyor_get_buffer(conv, &size);
// Populate buf directly...
conveyor_submit_buffer(conv, buf, actual_count, file_offset);
```

### 4. POSIX-like Usage (C API)
```c
conveyor_write(conv, application_ptr, data_len);
conveyor_read(conv, dest_ptr, read_len);
conveyor_lseek(conv, offset, SEEK_SET);
conveyor_flush(conv);
```

## License

`libconveyor` is distributed under the **BSD 3-Clause License**. See the [LICENSE.md](./LICENSE.md) file for full details.
