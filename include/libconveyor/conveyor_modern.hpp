#ifndef LIBCONVEYOR_MODERN_HPP
#define LIBCONVEYOR_MODERN_HPP

#include "libconveyor/conveyor.h"
#include <array>
#include <chrono> // std::chrono
#include <cstdint>
#include <memory> // std::unique_ptr
#include <span>   // C++20 std::span
#include <string>
#include <system_error> // std::error_code
#include <type_traits>  // std::enable_if, std::void_t
#include <variant>      // C++17
#include <vector>


namespace libconveyor {
namespace v2 {

using namespace std::chrono_literals;

// --- 1. Result Type (Poor man's std::expected) ---
template <typename T> class Result {
  std::variant<std::error_code, T> storage_;

public:
  Result(T val) : storage_(std::move(val)) {}
  Result(std::error_code ec) : storage_(ec) {}

  bool has_value() const { return std::holds_alternative<T>(storage_); }
  explicit operator bool() const { return has_value(); }

  T &value() { return std::get<T>(storage_); }
  const T &value() const { return std::get<T>(storage_); }

  std::error_code error() const {
    if (has_value())
      return std::error_code();
    return std::get<std::error_code>(storage_);
  }
};

// Specialization for void (success/failure only)
template <> class Result<void> {
  std::error_code ec_;

public:
  Result() : ec_() {}
  Result(std::error_code ec) : ec_(ec) {}

  bool has_value() const { return !ec_; }
  explicit operator bool() const { return !ec_; }
  std::error_code error() const { return ec_; }
};

// --- 2. SFINAE Detection for Contiguous Containers ---
// Detects objects that have .data() and .size()
template <typename T, typename = void>
struct is_contiguous : std::false_type {};

template <typename T>
struct is_contiguous<T, std::void_t<decltype(std::data(std::declval<T>())),
                                    decltype(std::size(std::declval<T>()))>>
    : std::true_type {};

// --- 3. Configuration Struct ---
struct Config {
  storage_handle_t handle;
  storage_operations_t ops;
  size_t write_capacity = 1024 * 1024;
  size_t read_capacity = 1024 * 1024;
  size_t max_write_capacity = 0; // 0 => same as write_capacity
  size_t max_read_capacity = 0;  // 0 => same as read_capacity
  size_t write_chunk_size = 0;   // 0 => library default
  size_t read_chunk_size = 0;    // 0 => library default
  int open_flags = O_RDWR;
};

// --- 3b. RAII Zero-Copy Pinned ReadView ---
// Holds a refcount/pin on the underlying prefetched buffer until consume()
// or destruction, returning a contiguous std::span<const uint8_t> up to the
// current buffer/segment boundary (BufRead::fill_buf semantics).
class ReadView {
  conveyor_t *conv_ = nullptr;
  conveyor_read_view_t view_{nullptr, 0, nullptr};
  bool active_ = false;

public:
  ReadView() = default;
  ReadView(conveyor_t *conv, conveyor_read_view_t view) noexcept
      : conv_(conv), view_(view), active_(view._pin != nullptr) {}

  ~ReadView() { release(); }

  ReadView(ReadView &&other) noexcept
      : conv_(other.conv_), view_(other.view_), active_(other.active_) {
    other.conv_ = nullptr;
    other.view_ = {nullptr, 0, nullptr};
    other.active_ = false;
  }

  ReadView &operator=(ReadView &&other) noexcept {
    if (this != &other) {
      release();
      conv_ = other.conv_;
      view_ = other.view_;
      active_ = other.active_;
      other.conv_ = nullptr;
      other.view_ = {nullptr, 0, nullptr};
      other.active_ = false;
    }
    return *this;
  }

  ReadView(const ReadView &) = delete;
  ReadView &operator=(const ReadView &) = delete;

  std::span<const uint8_t> span() const noexcept {
    return {static_cast<const uint8_t *>(view_.data), view_.size};
  }
  const uint8_t *data() const noexcept {
    return static_cast<const uint8_t *>(view_.data);
  }
  size_t size() const noexcept { return view_.size; }
  bool empty() const noexcept { return view_.size == 0; }
  explicit operator bool() const noexcept { return view_.size > 0; }

  void consume(size_t n) noexcept {
    if (active_ && conv_) {
      conveyor_read_consume(conv_, &view_, n);
      active_ = false;
    }
  }
  void consume_all() noexcept { consume(view_.size); }
  void release() noexcept { consume(0); }
};

// --- 4. The Modern Conveyor Class ---
class Conveyor {
private:
  struct Deleter {
    void operator()(conveyor_t *ptr) const { conveyor_destroy(ptr); }
  };
  std::unique_ptr<conveyor_t, Deleter> impl_;

public:
  Conveyor() = delete;

  // Explicit ownership transfer
  explicit Conveyor(conveyor_t *raw) : impl_(raw) {}

  // Move-only type
  Conveyor(Conveyor &&) noexcept = default;
  Conveyor &operator=(Conveyor &&) noexcept = default;
  Conveyor(const Conveyor &) = delete;
  Conveyor &operator=(const Conveyor &) = delete;

  // Factory
  static Result<Conveyor> create(const Config &cfg_v2) {
    conveyor_config_t cfg_c = {0};
    cfg_c.handle = cfg_v2.handle;
    cfg_c.flags = cfg_v2.open_flags;
    cfg_c.ops = cfg_v2.ops;
    cfg_c.initial_write_size = cfg_v2.write_capacity;
    cfg_c.initial_read_size = cfg_v2.read_capacity;
    cfg_c.max_write_size = cfg_v2.max_write_capacity > 0 ? cfg_v2.max_write_capacity : cfg_v2.write_capacity;
    cfg_c.max_read_size = cfg_v2.max_read_capacity > 0 ? cfg_v2.max_read_capacity : cfg_v2.read_capacity;
    cfg_c.write_chunk_size = cfg_v2.write_chunk_size;
    cfg_c.read_chunk_size = cfg_v2.read_chunk_size;

    conveyor_t *raw = conveyor_create(&cfg_c);
    if (!raw) {
      return std::error_code(errno, std::system_category());
    }
    return Conveyor(raw);
  }

  conveyor_t* impl_for_c_api() { return impl_.get(); }

  // --- Modern Write API ---
  // Accepts std::vector, std::string, std::array, etc.
  template <typename Container,
            typename = std::enable_if_t<is_contiguous<Container>::value>>
  Result<size_t> write(const Container &buffer) {
    const void *ptr = std::data(buffer);
    // C++17 std::size returns number of elements, we need byte size
    size_t len = std::size(buffer) * sizeof(typename Container::value_type);

    ssize_t res = conveyor_write(impl_.get(), ptr, len);

    if (res == LIBCONVEYOR_ERROR) {
      return std::error_code(errno, std::system_category());
    }
    return static_cast<size_t>(res);
  }

  // --- Modern Read API ---
  // Accepts mutable vector/string/array to fill
  template <typename Container,
            typename = std::enable_if_t<is_contiguous<Container>::value && !std::is_const_v<Container>>>
  Result<size_t> read(Container &buffer) {
    void *ptr = static_cast<void *>(std::data(buffer));
    size_t len = std::size(buffer) * sizeof(typename Container::value_type);

    ssize_t res = conveyor_read(impl_.get(), ptr, len);

    if (res == LIBCONVEYOR_ERROR) {
      return std::error_code(errno, std::system_category());
    }
    return static_cast<size_t>(res);
  }

  // --- Zero-Copy Pinned Read View API ---
  // Returns an RAII ReadView pinning up to max_bytes of contiguous prefetched data.
  // An empty ReadView (size() == 0) indicates EOF.
  Result<ReadView> peek(size_t max_bytes = 256 * 1024) {
    conveyor_read_view_t raw{nullptr, 0, nullptr};
    ssize_t res = conveyor_read_peek(impl_.get(), max_bytes, &raw);
    if (res == LIBCONVEYOR_ERROR) {
      return std::error_code(errno, std::system_category());
    }
    return ReadView(impl_.get(), raw);
  }

  // --- Seek ---
  Result<off_t> seek(off_t offset, int whence = SEEK_SET) {
    off_t res = conveyor_lseek(impl_.get(), offset, whence);
    if (res == LIBCONVEYOR_ERROR) {
      return std::error_code(errno, std::system_category());
    }
    return res;
  }

  // --- Flush ---
  Result<void> flush() {
    if (conveyor_flush(impl_.get()) != 0) {
      return std::error_code(errno, std::system_category());
    }
    return Result<void>();
  }

  // --- Stats ---
  struct Stats {
    size_t bytes_written;
    size_t bytes_read;
    std::chrono::milliseconds avg_write_latency;
    std::chrono::milliseconds avg_read_latency;
    size_t write_buffer_full_events;
    int last_error_code;
  };

  Stats stats() {
    conveyor_stats_t raw;
    conveyor_get_stats(impl_.get(), &raw);
    return Stats{raw.bytes_written,
                 raw.bytes_read,
                 std::chrono::milliseconds(raw.avg_write_latency_ms),
                 std::chrono::milliseconds(raw.avg_read_latency_ms),
                 raw.write_buffer_full_events,
                 raw.last_error_code};
  }

  int last_error() const noexcept {
    return impl_ ? conveyor_get_last_error(impl_.get()) : LIBCONVEYOR_ERROR;
  }
};

} // namespace v2
} // namespace libconveyor

#endif // LIBCONVEYOR_MODERN_HPP
