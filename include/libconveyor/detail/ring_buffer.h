#ifndef LIBCONVEYOR_DETAIL_RING_BUFFER_H
#define LIBCONVEYOR_DETAIL_RING_BUFFER_H

#include <memory>
#include <cstddef> // For size_t
#include <algorithm> // For std::min
#include <cstring> // For std::memcpy
#include <mutex>
#include <unordered_map>
#include <vector>

namespace libconveyor {

struct RingBuffer {
    std::shared_ptr<char[]> buffer;
    size_t capacity = 0;
    size_t head = 0;
    size_t tail = 0;
    size_t size = 0;

    static std::shared_ptr<char[]> allocate_pooled(size_t cap) {
        size_t actual_cap = cap > 0 ? cap : 1;
        static std::mutex s_mutex;
        static std::unordered_map<size_t, std::vector<char*>> s_bins;
        static size_t s_cached_bytes = 0;
        constexpr size_t kMaxCached = 256ULL * 1024 * 1024;

        char* raw = nullptr;
        bool from_cache = false;
        if (actual_cap >= 65536) {
            std::lock_guard<std::mutex> lock(s_mutex);
            auto it = s_bins.find(actual_cap);
            if (it != s_bins.end() && !it->second.empty()) {
                raw = it->second.back();
                it->second.pop_back();
                s_cached_bytes -= actual_cap;
                from_cache = true;
            }
        }
        if (!raw) {
            raw = new char[actual_cap];
            if (actual_cap >= 4096) {
                for (size_t off = 0; off < actual_cap; off += 4096) {
                    raw[off] = 0;
                }
            }
        }
        return std::shared_ptr<char[]>(raw, [actual_cap](char* p) {
            if (!p) return;
            if (actual_cap >= 65536) {
                std::lock_guard<std::mutex> lock(s_mutex);
                if (s_cached_bytes + actual_cap <= kMaxCached) {
                    s_bins[actual_cap].push_back(p);
                    s_cached_bytes += actual_cap;
                    return;
                }
            }
            delete[] p;
        });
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
        return std::min(capacity - size, capacity - head);
    }

    void commit_write(size_t bytes_written) {
        if (bytes_written == 0) return;
        head += bytes_written;
        if (head >= capacity) head -= capacity;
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
        head += bytes_to_write;
        if (head >= capacity) head -= capacity;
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
