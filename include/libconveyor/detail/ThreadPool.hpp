#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

extern "C" {
typedef void (*conveyor_tp_work_fn)(uint64_t ctx, uint64_t arg1, uint64_t arg2);
uint64_t conveyor_tp_create(uint64_t req_threads);
uint64_t conveyor_tp_get_shared(void);
void conveyor_tp_shutdown(uint64_t pool_raw);
void conveyor_tp_destroy(uint64_t pool_raw);
void conveyor_tp_submit(uint64_t pool_raw, conveyor_tp_work_fn fn_p, uint64_t ctx, uint64_t arg1, uint64_t arg2);
void conveyor_tp_parallel_for(uint64_t pool_raw, uint64_t first, uint64_t last, conveyor_tp_work_fn fn_p, uint64_t user_ctx);
}

namespace libconveyor {

// Thin header-only C++ adapter delegating directly to the verified pure-Telos ThreadPool
// (telos/modules/conveyor_threadpool.telos).
class ThreadPool : public std::enable_shared_from_this<ThreadPool> {
public:
    static std::shared_ptr<ThreadPool> get_shared_instance() {
        static auto* inst = new std::shared_ptr<ThreadPool>(
            std::shared_ptr<ThreadPool>(new ThreadPool(conveyor_tp_get_shared(), /*owned=*/false)));
        return *inst;
    }

    ThreadPool() : handle_(conveyor_tp_create(0)), owned_(true) {}

    ~ThreadPool() {
        if (owned_ && handle_ != 0) {
            conveyor_tp_destroy(handle_);
            handle_ = 0;
        }
    }

    void parallel_for(size_t first, size_t last, std::function<void(size_t, size_t)> fn) {
        if (handle_ == 0 || first >= last) return;
        conveyor_tp_parallel_for(
            handle_,
            static_cast<uint64_t>(first),
            static_cast<uint64_t>(last),
            &parallel_trampoline,
            reinterpret_cast<uint64_t>(&fn));
    }

    void submit_detached(std::function<void()> fn) {
        if (handle_ == 0) return;
        auto* heap_fn = new std::function<void()>(std::move(fn));
        conveyor_tp_submit(
            handle_,
            &detached_trampoline,
            reinterpret_cast<uint64_t>(heap_fn),
            0,
            0);
    }

    void shutdown() {
        if (handle_ != 0) {
            conveyor_tp_shutdown(handle_);
            if (owned_) {
                conveyor_tp_destroy(handle_);
            }
            handle_ = 0;
        }
    }

private:
    ThreadPool(uint64_t h, bool owned) : handle_(h), owned_(owned) {}

    static void parallel_trampoline(uint64_t ctx, uint64_t begin, uint64_t end) {
        auto* fn = reinterpret_cast<std::function<void(size_t, size_t)>*>(ctx);
        (*fn)(static_cast<size_t>(begin), static_cast<size_t>(end));
    }

    static void detached_trampoline(uint64_t ctx, uint64_t, uint64_t) {
        std::unique_ptr<std::function<void()>> fn(reinterpret_cast<std::function<void()>*>(ctx));
        if (fn && *fn) {
            (*fn)();
        }
    }

    uint64_t handle_ = 0;
    bool owned_ = false;
};

} // namespace libconveyor
