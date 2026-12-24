#include <gtest/gtest.h>

#include "conveyor_telos.h"
#include "libconveyor/detail/buffer_pool.hpp"
#include "libconveyor/detail/kalman_bdp.hpp"
#include "libconveyor/detail/ring_buffer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// 1. Compile-time C++20 <-> Telos IR v7 ABI Layout Parity Checks (align 64)
// ---------------------------------------------------------------------------
static_assert(alignof(SegmentLayout) == 64, "SegmentLayout must be 64-byte cache-line aligned");
static_assert(sizeof(SegmentLayout) == 192, "SegmentLayout must occupy exactly 3 cache lines (192 B)");
static_assert(offsetof(SegmentLayout, capacity) == 0, "Line 0: capacity at offset 0");
static_assert(offsetof(SegmentLayout, file_offset) == 8, "Line 0: file_offset at offset 8");
static_assert(offsetof(SegmentLayout, reserved_cursor) == 64, "Line 1: reserved_cursor at offset 64");
static_assert(offsetof(SegmentLayout, sealed_size) == 72, "Line 1: sealed_size at offset 72");
static_assert(offsetof(SegmentLayout, committed_bytes) == 128, "Line 2: committed_bytes at offset 128");
static_assert(offsetof(SegmentLayout, active_writers) == 136, "Line 2: active_writers at offset 136");
static_assert(offsetof(SegmentLayout, is_sealed) == 140, "Line 2: is_sealed at offset 140");

static_assert(sizeof(telos_arena) == 24, "telos_arena is { uint8_t*, int64_t, int64_t }");

// ---------------------------------------------------------------------------
// 2. Lock-Free Segment Reservation (Single-Threaded & 8-Thread Stress)
// ---------------------------------------------------------------------------
TEST(TelosConveyorParity, SegmentTryReserveSingleThread) {
    SegmentLayout seg{};
    seg.capacity = 1024;
    seg.file_offset = 4096;
    seg.reserved_cursor = 0;
    seg.sealed_size = 0;
    seg.committed_bytes = 0;
    seg.active_writers = 0;
    seg.is_sealed = 0;

    ReserveResult r1 = conveyor_seg_try_reserve(&seg, 600);
    EXPECT_EQ(r1.offset, 0u);
    EXPECT_EQ(r1.reserved, 600u);
    EXPECT_FALSE(r1.became_full);
    EXPECT_EQ(seg.active_writers, 1u);

    ReserveResult r2 = conveyor_seg_try_reserve(&seg, 600);
    EXPECT_EQ(r2.offset, 600u);
    EXPECT_EQ(r2.reserved, 424u);
    EXPECT_TRUE(r2.became_full);
    EXPECT_EQ(seg.active_writers, 2u);

    // Already full -> returns 0
    ReserveResult r3 = conveyor_seg_try_reserve(&seg, 16);
    EXPECT_EQ(r3.reserved, 0u);
    EXPECT_FALSE(r3.became_full);
    EXPECT_EQ(seg.active_writers, 2u);

    // Sealed segment -> immediately returns 0
    SegmentLayout sealed{};
    sealed.capacity = 1024;
    sealed.is_sealed = 1;
    ReserveResult r4 = conveyor_seg_try_reserve(&sealed, 64);
    EXPECT_EQ(r4.reserved, 0u);
    EXPECT_FALSE(r4.became_full);
}

TEST(TelosConveyorParity, SegmentTryReserveConcurrentZeroOverlap) {
    constexpr uint64_t kCap = 1024ULL * 1024ULL; // 1 MiB
    constexpr uint64_t kChunk = 512ULL;
    constexpr int kThreads = 8;

    SegmentLayout seg{};
    seg.capacity = kCap;
    seg.file_offset = 0;
    seg.reserved_cursor = 0;
    seg.sealed_size = 0;
    seg.committed_bytes = 0;
    seg.active_writers = 0;
    seg.is_sealed = 0;

    std::atomic<int> full_count{0};
    std::mutex ranges_mu;
    std::vector<std::pair<uint64_t, uint64_t>> ranges;

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&]() {
            std::vector<std::pair<uint64_t, uint64_t>> local;
            for (;;) {
                ReserveResult r = conveyor_seg_try_reserve(&seg, kChunk);
                if (r.reserved == 0) break;
                local.emplace_back(r.offset, r.offset + r.reserved);
                if (r.became_full) {
                    full_count.fetch_add(1, std::memory_order_relaxed);
                }
            }
            std::lock_guard<std::mutex> lk(ranges_mu);
            ranges.insert(ranges.end(), local.begin(), local.end());
        });
    }
    for (auto& w : workers) w.join();

    EXPECT_EQ(full_count.load(), 1);
    EXPECT_EQ(seg.active_writers, static_cast<uint32_t>(ranges.size()));

    std::sort(ranges.begin(), ranges.end());
    uint64_t cursor = 0;
    for (const auto& [lo, hi] : ranges) {
        EXPECT_EQ(lo, cursor) << "Gap or overlap detected in concurrent segment reservations";
        EXPECT_GT(hi, lo);
        cursor = hi;
    }
    EXPECT_EQ(cursor, kCap);
}

// ---------------------------------------------------------------------------
// 3. Snoop Overlap & Copy Differential Parity (including 62-bit file offsets)
// ---------------------------------------------------------------------------
TEST(TelosConveyorParity, SnoopOverlapAndCopyAllTopologies) {
    struct Case {
        int64_t read_start;
        int64_t read_len;
        int64_t seg_start;
        int64_t seg_len;
        bool valid;
        int64_t d_off;
        int64_t s_off;
        int64_t c_len;
    };

    const int64_t big = 1LL << 50; // 1 PiB file offset
    const std::vector<Case> cases = {
        {0, 0, 0, 10, false, 0, 0, 0},
        {0, 10, 0, 0, false, 0, 0, 0},
        {0, 10, 10, 10, false, 0, 0, 0},
        {20, 10, 0, 10, false, 0, 0, 0},
        {10, 20, 5, 40, true, 0, 5, 20},        // seg contains read
        {10, 20, 15, 5, true, 5, 0, 5},         // read contains seg
        {10, 20, 5, 10, true, 0, 5, 5},         // left overlap
        {10, 20, 25, 10, true, 15, 0, 5},       // right overlap
        {big + 100, 64, big + 80, 50, true, 0, 20, 30}, // 1 PiB offset, left overlap
        {big + 100, 64, big + 120, 100, true, 20, 0, 44}, // 1 PiB offset, right overlap
    };

    for (const auto& c : cases) {
        SnoopOverlap ov = conveyor_snoop_overlap(c.read_start, c.read_len, c.seg_start, c.seg_len);
        EXPECT_EQ(ov.valid, c.valid);
        if (c.valid) {
            EXPECT_EQ(ov.dest_offset, c.d_off);
            EXPECT_EQ(ov.src_offset, c.s_off);
            EXPECT_EQ(ov.copy_len, c.c_len);
        }

        std::vector<uint8_t> dst(static_cast<size_t>(c.read_len), 0xAA);
        std::vector<uint8_t> seg(static_cast<size_t>(c.seg_len));
        for (size_t i = 0; i < seg.size(); ++i) {
            seg[i] = static_cast<uint8_t>((i * 13 + 7) & 0xFF);
        }

        telos_mut_slice_u8 dst_sl{dst.empty() ? nullptr : dst.data(), c.read_len};
        telos_slice_u8 seg_sl{seg.empty() ? nullptr : seg.data(), c.seg_len};
        int64_t end_off = conveyor_snoop_copy(dst_sl, seg_sl, c.read_start, c.seg_start, c.seg_len);

        if (!c.valid) {
            EXPECT_EQ(end_off, 0);
            for (uint8_t b : dst) EXPECT_EQ(b, 0xAA);
        } else {
            EXPECT_EQ(end_off, c.d_off + c.c_len);
            for (int64_t i = 0; i < c.read_len; ++i) {
                if (i >= c.d_off && i < c.d_off + c.c_len) {
                    EXPECT_EQ(dst[static_cast<size_t>(i)], seg[static_cast<size_t>(c.s_off + (i - c.d_off))]);
                } else {
                    EXPECT_EQ(dst[static_cast<size_t>(i)], 0xAA);
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------
// 4. RingBuffer Differential Parity Against std::deque Reference
// ---------------------------------------------------------------------------
TEST(TelosConveyorParity, RingBufferWrapAndUnrollMatchesReference) {
    libconveyor::RingBuffer rb(128);
    std::deque<char> ref;

    uint8_t seq = 1;
    for (int iter = 0; iter < 200; ++iter) {
        size_t wlen = static_cast<size_t>((iter * 37 + 11) % 73);
        std::vector<char> in(wlen);
        for (size_t i = 0; i < wlen; ++i) in[i] = static_cast<char>(seq++);

        size_t expected_w = std::min(wlen, rb.available_space());
        size_t got_w = rb.write(in.data(), wlen);
        EXPECT_EQ(got_w, expected_w);
        for (size_t i = 0; i < got_w; ++i) ref.push_back(in[i]);
        EXPECT_EQ(rb.size, ref.size());

        // Trigger resize & shrink periodically while wrapped!
        if (iter == 60) {
            rb.resize(256);
            EXPECT_EQ(rb.capacity, 256u);
            EXPECT_EQ(rb.size, ref.size());
        } else if (iter == 120 && rb.size <= 160) {
            rb.shrink(160);
            EXPECT_EQ(rb.capacity, 160u);
            EXPECT_EQ(rb.size, ref.size());
        }

        size_t rlen = static_cast<size_t>((iter * 29 + 5) % 67);
        std::vector<char> out(rlen);
        size_t expected_r = std::min(rlen, ref.size());
        size_t got_r = rb.read(out.data(), rlen);
        EXPECT_EQ(got_r, expected_r);
        for (size_t i = 0; i < got_r; ++i) {
            EXPECT_EQ(out[i], ref.front());
            ref.pop_front();
        }
        EXPECT_EQ(rb.size, ref.size());
    }
}

// ---------------------------------------------------------------------------
// 5. Kalman BDP Controller Differential Parity
// ---------------------------------------------------------------------------
TEST(TelosConveyorParity, KalmanSnapAndObserveTrajectory) {
    EXPECT_EQ(libconveyor::KalmanBdpController::snap_pow2_clamped(0.0, 65536, 16777216), 65536u);
    EXPECT_EQ(libconveyor::KalmanBdpController::snap_pow2_clamped(65536.0, 65536, 16777216), 65536u);
    EXPECT_EQ(libconveyor::KalmanBdpController::snap_pow2_clamped(65537.0, 65536, 16777216), 131072u);
    EXPECT_EQ(libconveyor::KalmanBdpController::snap_pow2_clamped(1e12, 65536, 16777216), 16777216u);

    libconveyor::KalmanBdpController ctl;
    ctl.init(65536, 64ULL * 1024 * 1024);
    auto t0 = ctl.last_time;

    // High throughput (2 GiB/s over 10ms with 5ms latency) should recommend scaling up
    size_t scaled_up = 0;
    for (int i = 1; i <= 5; ++i) {
        size_t res = ctl.observe(20ULL * 1024 * 1024, 0.005, t0 + std::chrono::milliseconds(10 * i));
        if (res > 0) {
            scaled_up = res;
            EXPECT_GE(res, ctl.min_cap);
            EXPECT_LE(res, ctl.max_cap);
            EXPECT_EQ(res & (res - 1), 0u) << "Recommended bucket must be power of two";
        }
    }
    EXPECT_GT(scaled_up, 65536u);
}

// ---------------------------------------------------------------------------
// 6. Pool Buckets, StackBuf Header Packing, Scoped Bump Arena & Linear View
// ---------------------------------------------------------------------------
TEST(TelosConveyorParity, PoolBucketsAndSlabAlign) {
    EXPECT_EQ(conveyor_pool_bucket_index(0), -1);
    EXPECT_EQ(conveyor_pool_bucket_index(32768), -1);
    EXPECT_EQ(conveyor_pool_bucket_index(65536), 0);
    EXPECT_EQ(conveyor_pool_bucket_index(131072), 1);
    EXPECT_EQ(conveyor_pool_bucket_index(65536 + 1), -1);
    EXPECT_EQ(conveyor_pool_bucket_index(128ULL * 1024 * 1024), 11);
    EXPECT_EQ(conveyor_pool_bucket_index(256ULL * 1024 * 1024), -1);

    EXPECT_EQ(conveyor_pool_slab_align(1), 8u);
    EXPECT_EQ(conveyor_pool_slab_align(4095), 8u);
    EXPECT_EQ(conveyor_pool_slab_align(4096), 4096u);
    EXPECT_EQ(conveyor_pool_slab_align(1048576), 4096u);
}

TEST(TelosConveyorParity, StackBufHeaderPackZeroMalloc) {
    uint8_t out[16] = {};
    telos_mut_slice_u8 out_sl{out, 16};
    const uint32_t magic = 0x434F4E56u; // "CONV"
    const uint32_t payload_len = 0x00102030u;
    const uint64_t file_off = 0x0102030405060708ULL;

    int64_t n = conveyor_stack_header_pack(magic, payload_len, file_off, out_sl);
    EXPECT_EQ(n, 16);

    uint32_t got_magic = 0;
    uint32_t got_len = 0;
    uint64_t got_off = 0;
    std::memcpy(&got_magic, out + 0, 4);
    std::memcpy(&got_len, out + 4, 4);
    std::memcpy(&got_off, out + 8, 8);
    EXPECT_EQ(got_magic, magic);
    EXPECT_EQ(got_len, payload_len);
    EXPECT_EQ(got_off, file_off);
}

TEST(TelosConveyorParity, ScopedBumpArenaCoalesceZeroAlloc) {
    uint8_t slab[256] = {};
    telos_arena arena{slab, static_cast<int64_t>(sizeof(slab)), 0};

    const char* p1 = "hello-telos-";
    const char* p2 = "arena-zero-alloc!";
    const int64_t l1 = static_cast<int64_t>(std::strlen(p1));
    const int64_t l2 = static_cast<int64_t>(std::strlen(p2));

    uint8_t out[64] = {};
    int64_t n = conveyor_arena_coalesce_two(
        &arena,
        telos_slice_u8{reinterpret_cast<const uint8_t*>(p1), l1},
        telos_slice_u8{reinterpret_cast<const uint8_t*>(p2), l2},
        telos_mut_slice_u8{out, static_cast<int64_t>(sizeof(out))});

    EXPECT_EQ(n, l1 + l2);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(out), static_cast<size_t>(n)),
              "hello-telos-arena-zero-alloc!");
    EXPECT_EQ(arena.offset, l1 + l2);

    // Exhausted arena returns -1 cleanly without crashing or heap allocating
    telos_arena tiny{slab, 4, 0};
    int64_t fail = conveyor_arena_coalesce_two(
        &tiny,
        telos_slice_u8{reinterpret_cast<const uint8_t*>(p1), l1},
        telos_slice_u8{reinterpret_cast<const uint8_t*>(p2), l2},
        telos_mut_slice_u8{out, static_cast<int64_t>(sizeof(out))});
    EXPECT_EQ(fail, -1);
}

TEST(TelosConveyorParity, LinearReadViewUnpinRoundTrip) {
    int dummy_pin_storage = 42;
    LinearReadView view{};
    view.size = 4096;
    view.pin = static_cast<ConveyorPinHandle>(&dummy_pin_storage);

    ConveyorPinHandle unpinned = conveyor_linear_view_unpin(view);
    EXPECT_EQ(unpinned, static_cast<ConveyorPinHandle>(&dummy_pin_storage));
}

// ---------------------------------------------------------------------------
// 7. Milestone 9b IR v8 Hub: StorageOps fn_ptr, Telemetry, FlushGate CondVar, Arc Handoff
// ---------------------------------------------------------------------------
static_assert(alignof(TelemetryState) == 64, "TelemetryState must be 64-byte cache-line aligned");
static_assert(sizeof(telos_condvar) == 48, "telos_condvar must match Linux x86-64 pthread_cond_t (48 B)");

struct MockStorageCtx {
    std::vector<uint8_t> data;
    size_t write_calls = 0;
    size_t read_calls = 0;
};

static int64_t mock_pwrite(StorageHandle h, RawBuf buf, uint64_t count, int64_t offset) {
    auto* ctx = static_cast<MockStorageCtx*>(h);
    ++ctx->write_calls;
    if (offset < 0) return -1;
    const size_t end = static_cast<size_t>(offset) + static_cast<size_t>(count);
    if (ctx->data.size() < end) ctx->data.resize(end, 0);
    std::memcpy(ctx->data.data() + offset, buf, static_cast<size_t>(count));
    return static_cast<int64_t>(count);
}

static int64_t mock_pread(StorageHandle h, RawBuf buf, uint64_t count, int64_t offset) {
    auto* ctx = static_cast<MockStorageCtx*>(h);
    ++ctx->read_calls;
    if (offset < 0 || static_cast<size_t>(offset) >= ctx->data.size()) return 0;
    const size_t avail = ctx->data.size() - static_cast<size_t>(offset);
    const size_t take = std::min<size_t>(avail, static_cast<size_t>(count));
    std::memcpy(buf, ctx->data.data() + offset, take);
    return static_cast<int64_t>(take);
}

static int64_t mock_lseek(StorageHandle h, int64_t offset, int32_t whence) {
    auto* ctx = static_cast<MockStorageCtx*>(h);
    if (whence == 2) return static_cast<int64_t>(ctx->data.size()) + offset;
    return offset;
}

TEST(TelosConveyorParity, PipelinePlanAndStorageFnPtrWithTelemetry) {
    PipelinePlan plan = conveyor_pipeline_plan_config(
        4ULL * 1024 * 1024, 32ULL * 1024 * 1024,
        2ULL * 1024 * 1024, 32ULL * 1024 * 1024,
        0, 0);
    EXPECT_EQ(plan.write_chunk, 1024ULL * 1024);
    EXPECT_EQ(plan.write_align, 4096u);
    EXPECT_EQ(plan.write_bucket, 4); // 1 MiB = 64 KiB << 4
    EXPECT_EQ(plan.init_read_cap, 16ULL * 1024 * 1024);

    // Null fn_ptr safety (Z3-proved non-null guard before call_indirect)
    StorageOps null_ops{};
    TelemetryState tel{};
    uint8_t scratch[16] = {};
    IoTimedResult null_res = conveyor_pipeline_exec_write_op(null_ops, nullptr, scratch, 16, 0, &tel);
    EXPECT_FALSE(null_res.ok);
    EXPECT_EQ(null_res.bytes, -1);

    // Live C callback dispatch through Telos StorageOps + monotonic clock + Telemetry + Kalman
    MockStorageCtx ctx;
    StorageOps ops{mock_pwrite, mock_pread, mock_lseek};
    const char payload[] = "Telos IR v8 fn_ptr + telemetry!";
    const uint64_t plen = static_cast<uint64_t>(sizeof(payload));

    IoTimedResult wres = conveyor_pipeline_exec_write_op(
        ops, &ctx, const_cast<char*>(payload), plen, 0, &tel);
    EXPECT_TRUE(wres.ok);
    EXPECT_EQ(wres.bytes, static_cast<int64_t>(plen));
    EXPECT_EQ(ctx.write_calls, 1u);
    EXPECT_EQ(conveyor_storage_lseek(ops, &ctx, 0, 2), static_cast<int64_t>(plen));

    KalmanState kf{};
    kf.min_cap = 65536;
    kf.max_cap = 16777216;
    kf.current_bucket = 65536;
    kf.initialized = true;
    char read_back[64] = {};
    ReadOpOutcome rres = conveyor_pipeline_exec_read_op(
        ops, &ctx, read_back, plen, 0, &tel, &kf, 0.01);
    EXPECT_TRUE(rres.ok);
    EXPECT_EQ(rres.bytes_read, static_cast<int64_t>(plen));
    EXPECT_STREQ(read_back, payload);

    TelemetrySnapshot snap = conveyor_telemetry_snapshot_reset(&tel);
    EXPECT_EQ(snap.bytes_written, plen);
    EXPECT_EQ(snap.bytes_read, plen);
    EXPECT_EQ(snap.last_error_code, 0);
}

TEST(TelosConveyorParity, PipelineFlushGateCondVarAndArcHandoff) {
    // 1. Multi-threaded Arc<Mutex<HandoffState>> + Arc<CondVar> handoff in pure Telos
    EXPECT_EQ(conveyor_pipeline_arc_handoff_selftest(987654321LL), 987654321LL);

    // 2. CondVar + Mutex FlushGate wait_timeout (timeout=false, then signal wake=true)
    struct alignas(8) TelosMutexFlushGate {
        uint64_t pthread_mtx[5] = {};
        FlushGateState state{};
    };
    TelosMutexFlushGate gate{};
    gate.state.pending_requests = 1;
    gate.state.active_tasks = 1;
    telos_condvar cv{};

    auto* mtx_opaque = reinterpret_cast<void* const*>(&gate);
    // Quiet gate -> 5ms timeout returns false
    EXPECT_FALSE(conveyor_pipeline_flush_gate_wait(mtx_opaque, &cv, 5'000'000LL));

    // Producer thread drains and broadcasts condvar_notify_all
    std::thread drainer([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        conveyor_pipeline_flush_gate_update(mtx_opaque, &cv, 0, 0, 0, false);
    });
    EXPECT_TRUE(conveyor_pipeline_flush_gate_wait(mtx_opaque, &cv, 2'000'000'000LL));
    drainer.join();
}

} // namespace
