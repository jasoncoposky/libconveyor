#ifndef LIBCONVEYOR_DETAIL_BUFFER_POOL_HPP
#define LIBCONVEYOR_DETAIL_BUFFER_POOL_HPP

#include "libconveyor/detail/ThreadPool.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#ifdef LIBCONVEYOR_USE_TELOS
#ifndef LIBCONVEYOR_CONVEYOR_H
#include "conveyor_telos.h"
#else
extern "C" {
int32_t conveyor_pool_bucket_index(uint64_t size);
uint64_t conveyor_pool_slab_align(uint64_t size);
uint64_t conveyor_pool_acquire(uint64_t req_size, uint64_t req_align);
void conveyor_pool_release(uint64_t ptr, uint64_t size);
void conveyor_pool_prewarm(uint64_t total_bytes, uint64_t chunk_size, uint64_t align);
}
#endif
#endif

namespace libconveyor {

// Unified lock-sharded aligned slab pool shared by write Segments and RingBuffers.
// Power-of-2 sizes from 64 KiB (2^16) to 128 MiB (2^27) use dedicated per-size-class
// buckets with independent mutexes; non-power-of-2 sizes >= 64 KiB fall back to a
// secondary map so exact-size callers (e.g. 5 MiB) still hit the pool.
class BufferPool {
public:
    static BufferPool& instance() {
        static BufferPool* inst = new BufferPool();
        return *inst;
    }

    void* acquire(size_t size, size_t alignment = 4096) {
        if (size == 0) size = 1;
        if (alignment < sizeof(void*)) alignment = sizeof(void*);

        if (size >= kMinPooledSize) {
            int idx = pow2_bucket_index(size);
            if (idx >= 0) {
                auto& b = buckets_[static_cast<size_t>(idx)];
                std::lock_guard<std::mutex> lock(b.mutex);
                if (!b.ptrs.empty()) {
                    void* ptr = b.ptrs.back();
                    b.ptrs.pop_back();
                    cached_bytes_.fetch_sub(size, std::memory_order_relaxed);
                    return ptr;
                }
            } else {
                std::lock_guard<std::mutex> lock(fallback_mutex_);
                auto it = fallback_bins_.find(size);
                if (it != fallback_bins_.end() && !it->second.empty()) {
                    void* ptr = it->second.back();
                    it->second.pop_back();
                    cached_bytes_.fetch_sub(size, std::memory_order_relaxed);
                    return ptr;
                }
            }
        }

        void* raw_ptr = nullptr;
        if (posix_memalign(&raw_ptr, alignment, size) == 0 && raw_ptr != nullptr) {
            prefault(raw_ptr, size);
            return raw_ptr;
        }
        return nullptr;
    }

    void release(void* ptr, size_t size) {
        if (!ptr) return;
        if (size >= kMinPooledSize) {
            size_t cur = cached_bytes_.load(std::memory_order_relaxed);
            while (cur + size <= kMaxCachedBytes) {
                if (cached_bytes_.compare_exchange_weak(
                        cur, cur + size, std::memory_order_relaxed, std::memory_order_relaxed)) {
                    int idx = pow2_bucket_index(size);
                    if (idx >= 0) {
                        auto& b = buckets_[static_cast<size_t>(idx)];
                        std::lock_guard<std::mutex> lock(b.mutex);
                        b.ptrs.push_back(ptr);
                    } else {
                        std::lock_guard<std::mutex> lock(fallback_mutex_);
                        fallback_bins_[size].push_back(ptr);
                    }
                    return;
                }
            }
        }
        std::free(ptr);
    }

    std::shared_ptr<char[]> acquire_shared(size_t size, size_t alignment = 4096) {
        size_t actual_cap = size > 0 ? size : 1;
        char* raw = static_cast<char*>(acquire(actual_cap, alignment));
        return std::shared_ptr<char[]>(raw, [actual_cap](char* p) {
            if (p) {
                BufferPool::instance().release(p, actual_cap);
            }
        });
    }

    void prewarm(size_t total_bytes, size_t chunk_size, size_t alignment = 4096) {
        if (chunk_size < 1024 * 1024) return;
        size_t target = std::min(total_bytes, kMaxCachedBytes);
        size_t count = target / chunk_size;
        size_t existing = 0;

        int idx = pow2_bucket_index(chunk_size);
        if (idx >= 0) {
            auto& b = buckets_[static_cast<size_t>(idx)];
            std::lock_guard<std::mutex> lock(b.mutex);
            existing = b.ptrs.size();
        } else {
            std::lock_guard<std::mutex> lock(fallback_mutex_);
            existing = fallback_bins_[chunk_size].size();
        }
        if (existing >= count) return;
        count -= existing;

        std::vector<void*> to_release;
        to_release.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            void* p = acquire(chunk_size, alignment);
            if (p) to_release.push_back(p);
        }
        for (void* p : to_release) {
            release(p, chunk_size);
        }
    }

private:
    static constexpr size_t kMinPooledShift = 16; // 64 KiB
    static constexpr size_t kMaxPooledShift = 27; // 128 MiB
    static constexpr size_t kNumBuckets = kMaxPooledShift - kMinPooledShift + 1;
    static constexpr size_t kMinPooledSize = 1ULL << kMinPooledShift;
    static constexpr size_t kMaxCachedBytes = 1024ULL * 1024 * 1024; // 1 GiB

    struct alignas(64) Bucket {
        std::mutex mutex;
        std::vector<void*> ptrs;
    };

    static int pow2_bucket_index(size_t size) {
#ifdef LIBCONVEYOR_USE_TELOS
        return static_cast<int>(conveyor_pool_bucket_index(static_cast<uint64_t>(size)));
#else
        if (size < kMinPooledSize || (size & (size - 1)) != 0) return -1;
        size_t shift = static_cast<size_t>(__builtin_ctzll(size));
        if (shift < kMinPooledShift || shift > kMaxPooledShift) return -1;
        return static_cast<int>(shift - kMinPooledShift);
#endif
    }

    static void prefault(void* raw_ptr, size_t size) {
        char* p = static_cast<char*>(raw_ptr);
        if (size >= 1024 * 1024) {
            size_t num_pages = size / 4096;
            ThreadPool::get_shared_instance()->parallel_for(0, num_pages, [p](size_t begin, size_t end) {
                for (size_t i = begin; i < end; ++i) {
                    p[i * 4096] = 0;
                }
            });
        } else if (size >= 4096) {
            for (size_t off = 0; off < size; off += 4096) {
                p[off] = 0;
            }
        }
    }

    std::array<Bucket, kNumBuckets> buckets_;
    std::mutex fallback_mutex_;
    std::unordered_map<size_t, std::vector<void*>> fallback_bins_;
    alignas(64) std::atomic<size_t> cached_bytes_{0};
};

} // namespace libconveyor

#endif // LIBCONVEYOR_DETAIL_BUFFER_POOL_HPP
