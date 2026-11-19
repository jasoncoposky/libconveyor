#ifndef LIBCONVEYOR_CONVEYOR_H
#define LIBCONVEYOR_CONVEYOR_H

#include <stddef.h>   // For size_t

// MSVC specific definitions for ssize_t and off_t if they are not defined by other headers
#if defined(_MSC_VER)
#include <BaseTsd.h> // For SSIZE_T
#include <io.h>     // For _lseek, _read, _write
#include <fcntl.h>  // For _O_RDONLY, _O_WRONLY, _O_RDWR, _O_APPEND, _O_CREAT, _O_TRUNC
#ifndef off_t
#define off_t __int64
#endif
typedef int ssize_t; // Windows doesn't have ssize_t, use int for signed size
#else
#include <sys/types.h> // For off_t, ssize_t on POSIX systems
#include <unistd.h> // For lseek, read, write
#include <fcntl.h>  // For O_RDONLY, O_WRONLY, O_RDWR, O_APPEND, O_CREAT, O_TRUNC, O_ACCMODE
#endif

#define LIBCONVEYOR_ERROR (-1)

typedef void* storage_handle_t; // e.g., a file descriptor, or a pointer to a storage object

#ifdef __cplusplus
extern "C" {
#endif

// Opaque handle to the conveyor object
typedef struct conveyor_t conveyor_t;

// Represents the underlying storage handle
// Callbacks for the library to interact with the real storage
typedef struct {
    ssize_t (*pwrite)(storage_handle_t, const void*, size_t, off_t);
    ssize_t (*pread)(storage_handle_t, void*, size_t, off_t);
    off_t   (*lseek)(storage_handle_t, off_t, int);
} storage_operations_t;

// Statistics structure for observability
typedef struct {
    // Volume in the last window
    size_t bytes_written;
    size_t bytes_read;

    // Latency in the last window (in milliseconds)
    size_t avg_write_latency_ms;
    size_t avg_read_latency_ms;

    // Congestion events in the last window
    size_t write_buffer_full_events;

    // Persistent sticky error code
    int last_error_code;
} conveyor_stats_t;

// --- API Functions ---

// Configuration for creating a conveyor instance
typedef struct {
    storage_handle_t handle;
    int flags;
    storage_operations_t ops;
    size_t initial_write_size;
    size_t initial_read_size;
    size_t max_write_size;
    size_t max_read_size;

    // --- Performance Tuning ---
    size_t write_chunk_size; // Max bytes to coalesce in a single pwrite
    size_t read_chunk_size;  // Max bytes to prefetch in a single pread
} conveyor_config_t;

// Creates a conveyor instance with the specified configuration
conveyor_t* conveyor_create(const conveyor_config_t* cfg);

// --- Zero-Copy Segment Pool API ---

// Requests a writable buffer from the conveyor's pool.
// The returned buffer is owned by the caller until conveyor_submit_buffer is called.
void* conveyor_get_buffer(conveyor_t* conv, size_t* size);

// Submits a buffer previously acquired from conveyor_get_buffer for asynchronous write.
// The conveyor takes ownership of the buffer and will eventually return it to the pool.
ssize_t conveyor_submit_buffer(conveyor_t* conv, void* buf, size_t size, off_t file_offset);

// Releases a buffer back to the pool without submitting it.
void conveyor_release_buffer(conveyor_t* conv, void* buf);

// --- Zero-Copy Pinned Read View API ---
// Represents a contiguous, pinned slice of prefetched data (up to the current
// buffer/segment boundary, like Rust's BufRead::fill_buf).
// The caller MUST call conveyor_read_consume(conv, &view, bytes_consumed)
// (even with bytes_consumed == 0) to unpin the underlying buffer.
typedef struct {
    const void* data;
    size_t size;
    void* _pin; // Opaque internal pin handle (do not modify)
} conveyor_read_view_t;

// Peeks up to max_bytes of contiguous prefetched data without copying.
// Returns bytes available (> 0), 0 on EOF, or LIBCONVEYOR_ERROR (-1) on error.
ssize_t conveyor_read_peek(conveyor_t* conv, size_t max_bytes, conveyor_read_view_t* view);

// Advances the read cursor by bytes_consumed (<= view->size) and releases the pin.
// Returns 0 on success or LIBCONVEYOR_ERROR (-1) on error.
int conveyor_read_consume(conveyor_t* conv, conveyor_read_view_t* view, size_t bytes_consumed);


// Destroys the conveyor, flushing any remaining data in the write buffer
void conveyor_destroy(conveyor_t* conv);

// POSIX-like I/O operations
ssize_t conveyor_write(conveyor_t* conv, const void* buf, size_t count);
ssize_t conveyor_read(conveyor_t* conv, void* buf, size_t count);
off_t conveyor_lseek(conveyor_t* conv, off_t offset, int whence);

// Forces a flush of the write-buffer to the underlying storage
int conveyor_flush(conveyor_t* conv);

// Retrieves the latest statistics, resetting the counters for the next window.
int conveyor_get_stats(conveyor_t* conv, conveyor_stats_t* stats);

// Stops the worker threads without destroying the conveyor object
void conveyor_stop(conveyor_t* conv);

// Returns 0 when healthy, the sticky positive errno on error, or LIBCONVEYOR_ERROR (-1) with errno=EINVAL if conv is null.
// Does NOT reset telemetry window counters.
int conveyor_get_last_error(conveyor_t* conv);

// Clears any sticky error code in the conveyor.
int conveyor_clear_error(conveyor_t* conv);

#ifdef __cplusplus
} // End extern "C" block

// C++-only declarations
namespace libconveyor {
    struct RingBuffer; // Forward declaration
}
#endif

#endif // LIBCONVEYOR_CONVEYOR_H