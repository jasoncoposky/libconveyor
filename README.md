<p align="center">
  <img src="assets/libconveyor_logo.jpg" alt="libconveyor Logo" width="500"/>
</p>

# libconveyor: High-Performance I/O Buffering Library

[![License](https://img.shields.io/badge/License-BSD_3--Clause-blue.svg)](https://opensource.org/licenses/BSD-3-Clause)

`libconveyor` is a cross-platform C++20 library designed to significantly accelerate I/O operations by implementing a highly efficient, asynchronous, and adaptive buffering layer between the application and the underlying storage system.

## Key Features

- **Extreme Handoff (1000x Speedup)**: Achieve spectacular I/O acceleration by decoupling application threads from slow backend storage.
- **Zero-Copy Segment Pool**: High-performance API for direct ownership handoff of pre-allocated, hardware-aligned memory segments.
- **Lock-Free Atomic Reservation**: Uses atomic cursors to allow multiple threads to submit data in parallel without central mutex contention.
- **Compute Foundation (Citor)**: Leverages the **citor** high-performance thread pool for sub-microsecond task dispatch and hardware-topology awareness.
- **Wait-Free Metadata Queue**: Integrated **moodycamel::ConcurrentQueue** for zero-latency task handoff between producers and workers.
- **Eager Prefaulted Headroom**: Pre-allocates and prefaults up to 8GB of Segment Pool to eliminate "Page Fault Storms" on the hot path.
- **Adaptive Buffer Management**: Automatically scales I/O buffers from 32MB up to 2GB based on workload demand and latency.
- **Read-Ahead Prefetching**: Proactively fetches massive data chunks (configurable up to 128MB+) to serve reads at RAM speeds.
- **Unified C/C++ API**: Provides a stable C-style interface for easy integration into legacy and modern systems.

## Performance & Scalability (Verified Production Build)

`libconveyor` is designed for extreme throughput on high-latency links. The metrics below represent a Release build (`-O3`) running against the benchmark suite with simulated backend latency (1–2 ms).

| Metric | Raw POSIX (Blocking) | **libconveyor** (Async) | Speedup |
| :--- | :--- | :--- | :--- |
| **Write Latency (Avg, 4 KB blocks @ 2 ms)** | 2,110 μs | **2.40 μs** | **~880x** |
| **Write Handoff Throughput (10 MB / 4 KB @ 2 ms)** | 1.85 MB/s | **1,490.24 MB/s** | **805.0x** |
| **Read Latency (Avg, 4 KB blocks @ 2 ms)** | 2,112 μs | **8.17 μs** | **~258x** |
| **Read Throughput (Prefetching, 10 MB / 4 KB @ 2 ms)** | 1.85 MB/s | **472.77 MB/s** | **255.7x** |
| **Mixed Workload (Concurrent Write + Read @ 100 μs)** | - | **887.12–913.14 MB/s** (`10.95–11.27 ms`) | - |
| **Parallel 1 GB Write + Disk Flush (1–8 Threads @ 1 ms)** | - | **538.09–568.77 MB/s** (`1.80–1.90 s`) | - |
| **Parallel 1 GB Write + Disk Flush (16 Threads @ 1 ms)** | - | **369.79 MB/s** (`2.77 s`) | - |

*Simulated 1–2 ms backend latency (`conveyor_benchmark`, `conveyor_read_benchmark`, `conveyor_mixed_benchmark`, `conveyor_multi_benchmark`). Single-stream write throughput reflects application-to-conveyor enqueue speed; parallel 1 GB benchmark includes full end-to-end `conveyor_flush` to disk.*

### Extreme Scalability (2,000 Simultaneous Streams)
| Foundation | Total Time | Throughput | Result |
| :--- | :--- | :--- | :--- |
| **Dedicated Threads** | 14.9s | 16.7 MB/s | System Unstable |
| **Citor Tasks** | **2.5s** | **97.8 MB/s** | **~6x Speedup** |

*Simulated 1ms backend latency. Benchmarks run on standard hardware.*

## Key Architectural Features

### 1. Parallel "Reserve-and-Copy" Handoff
Unlike standard buffers that lock during the entire copy, `libconveyor` uses an atomic reservation system. Multiple threads can reserve slices of the 32MB segment and perform their `memcpy` operations in parallel, completely bypassing global mutex contention on the hot path.

### 2. Enterprise Scaling & Stability
Built for high-concurrency server environments (like iRODS).
*   **Persistent Singleton Engine:** Background worker threads are managed via a persistent, reference-counted singleton. This amortizes calibration costs and eliminates affinity races during rapid creation/destruction cycles.
*   **Adaptive Buffer Management:** Starts with conservative initial allocations and grows on-demand, minimizing the memory footprint for small files while scaling to 2GB+ for massive data movements.

### 3. Snoop Pattern Consistency
Ensures strict read-after-write consistency. `conveyor_read` intelligently "snoops" the active write buffers and overlays unflushed data over the storage-backed read cache. This allows for sub-100μs read latencies without risking stale data.

### 4. Shared Ownership & Robust Lifecycle
Built for mission-critical services.
*   **Memory Safety:** Uses a shared-ownership model for I/O segments to eliminate race-induced use-after-free or double-free scenarios.
*   **Deterministic Shutdown:** Instance-owned thread pools ensure clean teardown without static destructor races or affinity conflicts.

- **Enterprise-Grade Stability**: Achieved **96.15% line coverage** in core logic through rigorous unit and multi-threaded stress testing.
...
## Test Rigor & Coverage

`libconveyor` is developed with a "Verification First" philosophy.
- **96.15% Code Coverage**: Verified via `gcov` and `lcov` for the core I/O logic (`conveyor.cpp`).
- **Parallel Stress Testing**: Includes a dedicated multi-threaded suite that simulates intense producer-consumer contention to hunt for race conditions.
- **Shared Ownership Verification**: Specialized tests ensure memory safety and zero leaks during asynchronous flush and prefetch cycles.
- **Corner Case Hardening**: Extensive coverage for partial OS writes, early EOF conditions, and I/O error propagation.

## Installation & Usage

### 1. Build
```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j$(nproc)
```

### 2. Zero-Copy Usage (Maximum Performance)
```c
#include "libconveyor/conveyor.h"

size_t size = 0;
void* buf = conveyor_get_buffer(conv, &size);
// Write data directly into buf...
conveyor_submit_buffer(conv, buf, actual_count, file_offset);
```

### 3. POSIX-like Usage
```c
conveyor_write(conv, application_ptr, data_len);
```

Detailed API documentation is available in [API.md](API.md).

## License

`libconveyor` is distributed under the **BSD 3-Clause License**. See the [LICENSE.md](./LICENSE.md) file for full details.
