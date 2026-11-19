#ifndef LIBCONVEYOR_DETAIL_TELEMETRY_HPP
#define LIBCONVEYOR_DETAIL_TELEMETRY_HPP

#include "libconveyor/conveyor.h"
#include <atomic>
#include <cstddef>

namespace libconveyor {

struct Telemetry {
    std::atomic<size_t> bytes_written{0};
    std::atomic<size_t> bytes_read{0};
    std::atomic<size_t> write_latency_us_sum{0};
    std::atomic<size_t> write_ops_count{0};
    std::atomic<size_t> read_latency_us_sum{0};
    std::atomic<size_t> read_ops_count{0};
    std::atomic<size_t> write_buffer_full_events{0};
    std::atomic<int> last_error_code{0};

    void record_write_op(size_t bytes, size_t lat_us, bool success) {
        write_latency_us_sum.fetch_add(lat_us, std::memory_order_relaxed);
        write_ops_count.fetch_add(1, std::memory_order_relaxed);
        if (success) {
            bytes_written.fetch_add(bytes, std::memory_order_relaxed);
        }
    }

    void record_read_op(size_t bytes, size_t lat_us) {
        read_latency_us_sum.fetch_add(lat_us, std::memory_order_relaxed);
        read_ops_count.fetch_add(1, std::memory_order_relaxed);
        if (bytes > 0) {
            bytes_read.fetch_add(bytes, std::memory_order_relaxed);
        }
    }

    void record_buffer_full() {
        write_buffer_full_events.fetch_add(1, std::memory_order_relaxed);
    }

    void set_error(int err) {
        last_error_code.store(err ? err : EIO, std::memory_order_release);
    }

    int last_error() const {
        return last_error_code.load(std::memory_order_acquire);
    }

    void clear_error() {
        last_error_code.store(0, std::memory_order_release);
    }

    void snapshot_and_reset(conveyor_stats_t* out) {
        out->bytes_written = bytes_written.exchange(0, std::memory_order_relaxed);
        out->bytes_read = bytes_read.exchange(0, std::memory_order_relaxed);

        size_t w_ops = write_ops_count.exchange(0, std::memory_order_relaxed);
        size_t w_lat = write_latency_us_sum.exchange(0, std::memory_order_relaxed);
        out->avg_write_latency_ms = w_ops > 0 ? (w_lat / w_ops) / 1000 : 0;

        size_t r_ops = read_ops_count.exchange(0, std::memory_order_relaxed);
        size_t r_lat = read_latency_us_sum.exchange(0, std::memory_order_relaxed);
        out->avg_read_latency_ms = r_ops > 0 ? (r_lat / r_ops) / 1000 : 0;

        out->write_buffer_full_events = write_buffer_full_events.exchange(0, std::memory_order_relaxed);
        out->last_error_code = last_error_code.load(std::memory_order_acquire);
    }
};

} // namespace libconveyor

#endif // LIBCONVEYOR_DETAIL_TELEMETRY_HPP
