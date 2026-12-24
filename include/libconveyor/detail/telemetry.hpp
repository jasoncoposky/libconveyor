#ifndef LIBCONVEYOR_DETAIL_TELEMETRY_HPP
#define LIBCONVEYOR_DETAIL_TELEMETRY_HPP

#include "libconveyor/conveyor.h"
#include <atomic>
#include <cerrno>
#include <cstddef>
#ifdef LIBCONVEYOR_USE_TELOS
#include "conveyor_telos.h"
#endif

namespace libconveyor {

struct Telemetry {
#ifdef LIBCONVEYOR_USE_TELOS
    TelemetryState telos_state{};

    void record_write_op(size_t bytes, size_t lat_us, bool success) {
        conveyor_telemetry_record_write(&telos_state, static_cast<uint64_t>(bytes),
                                        static_cast<uint64_t>(lat_us), success);
    }

    void record_read_op(size_t bytes, size_t lat_us) {
        conveyor_telemetry_record_read(&telos_state, static_cast<uint64_t>(bytes),
                                       static_cast<uint64_t>(lat_us));
    }

    void record_buffer_full() {
        conveyor_telemetry_record_buffer_full(&telos_state);
    }

    void set_error(int err) {
        conveyor_telemetry_set_error(&telos_state, static_cast<int32_t>(err));
    }

    int last_error() const {
        return static_cast<int>(conveyor_telemetry_get_error(&telos_state));
    }

    void clear_error() {
        conveyor_telemetry_clear_error(&telos_state);
    }

    void snapshot_and_reset(conveyor_stats_t* out) {
        TelemetrySnapshot snap = conveyor_telemetry_snapshot_reset(&telos_state);
        out->bytes_written = static_cast<size_t>(snap.bytes_written);
        out->bytes_read = static_cast<size_t>(snap.bytes_read);
        out->avg_write_latency_ms = static_cast<size_t>(snap.avg_write_latency_ms);
        out->avg_read_latency_ms = static_cast<size_t>(snap.avg_read_latency_ms);
        out->write_buffer_full_events = static_cast<size_t>(snap.write_buffer_full_events);
        out->last_error_code = static_cast<int>(snap.last_error_code);
    }
#else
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
#endif
};

} // namespace libconveyor

#endif // LIBCONVEYOR_DETAIL_TELEMETRY_HPP
