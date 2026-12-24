#ifndef LIBCONVEYOR_DETAIL_RING_BUFFER_H
#define LIBCONVEYOR_DETAIL_RING_BUFFER_H

#include "libconveyor/detail/buffer_pool.hpp"
#include <memory>
#include <cstddef> // For size_t
#include <algorithm> // For std::min
#include <cstring> // For std::memcpy

#ifdef LIBCONVEYOR_USE_TELOS
#ifndef LIBCONVEYOR_CONVEYOR_H
#include "conveyor_telos.h"
#else
#include <stdint.h>
extern "C" {
typedef struct telos_slice_u8 { const uint8_t* ptr; int64_t len; } telos_slice_u8;
typedef struct telos_mut_slice_u8 { uint8_t* ptr; int64_t len; } telos_mut_slice_u8;
typedef struct RingMeta { int64_t capacity; int64_t head; int64_t tail; int64_t size; } RingMeta;
int64_t conveyor_ring_contiguous_writable(const RingMeta* m);
int64_t conveyor_ring_contiguous_readable(const RingMeta* m);
void conveyor_ring_commit_write(RingMeta* m, int64_t bytes_written);
int64_t conveyor_ring_write(RingMeta* m, telos_mut_slice_u8 ring, telos_slice_u8 src);
int64_t conveyor_ring_read(RingMeta* m, telos_slice_u8 ring, telos_mut_slice_u8 dst);
int64_t conveyor_ring_unroll(RingMeta* m, telos_slice_u8 old_buf, telos_mut_slice_u8 new_buf);
}
#endif
#endif

namespace libconveyor {

struct RingBuffer {
    std::shared_ptr<char[]> buffer;
    size_t capacity = 0;
    size_t head = 0;
    size_t tail = 0;
    size_t size = 0;

    static constexpr size_t kTelosMaxRingCap = 1073741824ULL;

#ifdef LIBCONVEYOR_USE_TELOS
    RingMeta to_telos_meta() const {
        RingMeta m{};
        m.capacity = static_cast<int64_t>(capacity);
        m.head = static_cast<int64_t>(head);
        m.tail = static_cast<int64_t>(tail);
        m.size = static_cast<int64_t>(size);
        return m;
    }

    void from_telos_meta(const RingMeta& m) {
        capacity = static_cast<size_t>(m.capacity);
        head = static_cast<size_t>(m.head);
        tail = static_cast<size_t>(m.tail);
        size = static_cast<size_t>(m.size);
    }
#endif

    static std::shared_ptr<char[]> allocate_pooled(size_t cap) {
        size_t actual_cap = cap > 0 ? cap : 1;
#ifdef LIBCONVEYOR_USE_TELOS
        size_t align_sz = static_cast<size_t>(conveyor_pool_slab_align(static_cast<uint64_t>(actual_cap)));
#else
        size_t align_sz = (actual_cap >= 4096) ? 4096 : sizeof(void*);
#endif
        return BufferPool::instance().acquire_shared(actual_cap, align_sz);
    }

    explicit RingBuffer(size_t cap)
        : buffer(allocate_pooled(cap)), capacity(cap > 0 ? cap : 1) {
    }

    // Unrolls the circular buffer into a new linear buffer of `new_capacity`.
    // Thread-Safety: Must be called under lock.
    void resize(size_t new_capacity) {
        if (new_capacity <= capacity) return;
        reallocate(new_capacity);
    }

    // Shrinks the circular buffer to `new_capacity` when `new_capacity >= size`.
    // Thread-Safety: Must be called under lock.
    void shrink(size_t new_capacity) {
        if (new_capacity >= capacity || new_capacity < size || new_capacity == 0) return;
        reallocate(new_capacity);
    }

    void reallocate(size_t new_capacity) {
        std::shared_ptr<char[]> new_buffer = allocate_pooled(new_capacity);

#ifdef LIBCONVEYOR_USE_TELOS
        if (capacity > 0 && capacity <= kTelosMaxRingCap &&
            new_capacity > 0 && new_capacity <= kTelosMaxRingCap &&
            new_capacity >= size && head < capacity && tail < capacity && size <= capacity) {
            RingMeta m = to_telos_meta();
            telos_slice_u8 old_sl{
                reinterpret_cast<const uint8_t*>(buffer.get()),
                static_cast<int64_t>(capacity)
            };
            telos_mut_slice_u8 new_sl{
                reinterpret_cast<uint8_t*>(new_buffer.get()),
                static_cast<int64_t>(new_capacity)
            };
            (void)conveyor_ring_unroll(&m, old_sl, new_sl);
            buffer = std::move(new_buffer);
            from_telos_meta(m);
            return;
        }
#endif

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
        head = (size == capacity) ? 0 : size;
        tail = 0;
    }

    // Allocates a fresh backing array and resets indices so an in-flight unlocked
    // pread holding a shared_ptr to the old array cannot corrupt new data.
    void reset_buffer() {
        buffer = allocate_pooled(capacity);
        head = 0;
        tail = 0;
        size = 0;
    }

    size_t contiguous_writable_bytes() const {
#ifdef LIBCONVEYOR_USE_TELOS
        if (capacity > 0 && capacity <= kTelosMaxRingCap && head < capacity && size <= capacity) {
            RingMeta m = to_telos_meta();
            return static_cast<size_t>(conveyor_ring_contiguous_writable(&m));
        }
#endif
        return std::min(capacity - size, capacity - head);
    }

    size_t contiguous_readable_bytes() const {
#ifdef LIBCONVEYOR_USE_TELOS
        if (capacity > 0 && capacity <= kTelosMaxRingCap && tail < capacity && size <= capacity) {
            RingMeta m = to_telos_meta();
            return static_cast<size_t>(conveyor_ring_contiguous_readable(&m));
        }
#endif
        return std::min(size, capacity - tail);
    }

    void commit_write(size_t bytes_written) {
        if (bytes_written == 0) return;
#ifdef LIBCONVEYOR_USE_TELOS
        if (capacity > 0 && capacity <= kTelosMaxRingCap && head < capacity && size <= capacity &&
            bytes_written <= capacity - size) {
            RingMeta m = to_telos_meta();
            conveyor_ring_commit_write(&m, static_cast<int64_t>(bytes_written));
            from_telos_meta(m);
            return;
        }
#endif
        head += bytes_written;
        if (head >= capacity) head -= capacity;
        size += bytes_written;
    }

    size_t write(const char* data, size_t len) {
        if (len == 0) return 0;

#ifdef LIBCONVEYOR_USE_TELOS
        if (data != nullptr && capacity > 0 && capacity <= kTelosMaxRingCap &&
            len <= kTelosMaxRingCap && head < capacity && size <= capacity) {
            RingMeta m = to_telos_meta();
            telos_mut_slice_u8 ring_sl{
                reinterpret_cast<uint8_t*>(buffer.get()),
                static_cast<int64_t>(capacity)
            };
            telos_slice_u8 src_sl{
                reinterpret_cast<const uint8_t*>(data),
                static_cast<int64_t>(len)
            };
            int64_t written = conveyor_ring_write(&m, ring_sl, src_sl);
            from_telos_meta(m);
            return static_cast<size_t>(written);
        }
#endif

        size_t bytes_to_write = std::min(len, capacity - size);
        if (bytes_to_write == 0) return 0;

        size_t first_chunk_len = std::min(bytes_to_write, capacity - head);
        std::memcpy(buffer.get() + head, data, first_chunk_len);

        if (bytes_to_write > first_chunk_len) {
            std::memcpy(buffer.get(), data + first_chunk_len, bytes_to_write - first_chunk_len);
        }
        head += bytes_to_write;
        if (head >= capacity) head -= capacity;
        size += bytes_to_write;

        return bytes_to_write;
    }

    size_t read(char* data, size_t len) {
        if (len == 0) return 0;

#ifdef LIBCONVEYOR_USE_TELOS
        if (data != nullptr && capacity > 0 && capacity <= kTelosMaxRingCap &&
            len <= kTelosMaxRingCap && tail < capacity && size <= capacity) {
            RingMeta m = to_telos_meta();
            telos_slice_u8 ring_sl{
                reinterpret_cast<const uint8_t*>(buffer.get()),
                static_cast<int64_t>(capacity)
            };
            telos_mut_slice_u8 dst_sl{
                reinterpret_cast<uint8_t*>(data),
                static_cast<int64_t>(len)
            };
            int64_t rd = conveyor_ring_read(&m, ring_sl, dst_sl);
            from_telos_meta(m);
            return static_cast<size_t>(rd);
        }
#endif

        size_t bytes_to_read = std::min(len, size);
        if (bytes_to_read == 0) return 0;

        if (data != nullptr) {
            size_t first_chunk_len = std::min(bytes_to_read, capacity - tail);
            std::memcpy(data, buffer.get() + tail, first_chunk_len);
            if (bytes_to_read > first_chunk_len) {
                std::memcpy(data + first_chunk_len, buffer.get(), bytes_to_read - first_chunk_len);
            }
        }

        tail += bytes_to_read;
        if (tail >= capacity) tail -= capacity;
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
