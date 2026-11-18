#ifndef LIBCONVEYOR_DETAIL_KALMAN_BDP_HPP
#define LIBCONVEYOR_DETAIL_KALMAN_BDP_HPP

#include <algorithm>
#include <chrono>
#include <cstddef>

namespace libconveyor {

struct KalmanBdpController {
    // 2-state Kalman filter for throughput [rate (B/s), accel (B/s^2)]
    double rate = 0.0;
    double accel = 0.0;
    double p00 = 1e12, p01 = 0.0, p10 = 0.0, p11 = 1e12;

    // 1-state Kalman filter for backend latency (seconds)
    double lat_sec = 0.0;
    double lat_p = 1.0;

    // Noise parameters
    double q_rate = 1e10;
    double q_accel = 1e11;
    double q_lat = 1e-7;
    double r_lat = 1e-6;

    size_t min_cap = 0;
    size_t max_cap = 0;
    size_t current_bucket = 0;
    size_t candidate_bucket = 0;
    int candidate_hits = 0;
    bool initialized = false;

    std::chrono::steady_clock::time_point last_time{};
    size_t accum_bytes = 0;

    void init(size_t min_c, size_t max_c) {
        min_cap = min_c;
        max_cap = max_c;
        current_bucket = min_c;
        candidate_bucket = min_c;
        candidate_hits = 0;
        last_time = std::chrono::steady_clock::now();
        accum_bytes = 0;
        initialized = true;
    }

    static size_t snap_pow2_clamped(double target, size_t min_c, size_t max_c) {
        if (target <= static_cast<double>(min_c)) return min_c;
        if (target >= static_cast<double>(max_c)) return max_c;
        size_t b = 1;
        while (b < static_cast<size_t>(target) && b < max_c) {
            b <<= 1;
        }
        return std::clamp(b, min_c, max_c);
    }

    // Observe a completed backend I/O operation (called under lock, off hot path).
    // Returns a new target capacity if a resize is recommended, or 0 if no change.
    size_t observe(size_t bytes_transferred,
                   double measured_lat_sec,
                   std::chrono::steady_clock::time_point now) {
        if (!initialized || max_cap <= min_cap) return 0;

        if (measured_lat_sec > 0.0) {
            if (lat_sec == 0.0) {
                lat_sec = measured_lat_sec;
            } else {
                double p_pred = lat_p + q_lat;
                double k = p_pred / (p_pred + r_lat);
                lat_sec = lat_sec + k * (measured_lat_sec - lat_sec);
                lat_p = (1.0 - k) * p_pred;
            }
        }

        accum_bytes += bytes_transferred;
        double dt = std::chrono::duration<double>(now - last_time).count();
        if (dt < 0.001) {
            return 0;
        }
        last_time = now;
        double z_rate = static_cast<double>(accum_bytes) / dt;
        accum_bytes = 0;

        if (rate == 0.0) {
            rate = z_rate;
            accel = 0.0;
        } else {
            double rate_pred = std::max(0.0, rate + accel * dt);
            double accel_pred = accel;

            double fp00 = p00 + dt * p10;
            double fp01 = p01 + dt * p11;
            double fp10 = p10;
            double fp11 = p11;

            double pp00 = fp00 + dt * fp01 + q_rate * dt;
            double pp01 = fp01;
            double pp10 = fp10 + dt * fp11;
            double pp11 = fp11 + q_accel * dt;

            double y = z_rate - rate_pred;
            double s = pp00 + std::max(1e6, 0.05 * z_rate * z_rate);
            double k0 = pp00 / s;
            double k1 = pp10 / s;

            rate = std::max(0.0, rate_pred + k0 * y);
            accel = accel_pred + k1 * y;

            p00 = (1.0 - k0) * pp00;
            p01 = (1.0 - k0) * pp01;
            p10 = pp10 - k1 * pp00;
            p11 = pp11 - k1 * pp01;
        }

        double lookahead = std::max(lat_sec, 0.002);
        double predicted_rate = std::max(rate, rate + accel * lookahead);
        double bdp = predicted_rate * std::max(lat_sec, 0.0005);
        size_t target = snap_pow2_clamped(4.0 * bdp, min_cap, max_cap);

        if (target == current_bucket) {
            candidate_hits = 0;
            candidate_bucket = target;
            return 0;
        }

        if (target > current_bucket) {
            if (target >= current_bucket * 4 || (target == candidate_bucket && ++candidate_hits >= 1)) {
                current_bucket = target;
                candidate_hits = 0;
                return target;
            }
            candidate_bucket = target;
            candidate_hits = 1;
        } else if (target <= current_bucket / 4) {
            if (target == candidate_bucket) {
                if (++candidate_hits >= 4) {
                    current_bucket = target;
                    candidate_hits = 0;
                    return target;
                }
            } else {
                candidate_bucket = target;
                candidate_hits = 1;
            }
        }
        return 0;
    }
};

} // namespace libconveyor

#endif // LIBCONVEYOR_DETAIL_KALMAN_BDP_HPP
