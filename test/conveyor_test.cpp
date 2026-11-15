#include "libconveyor/conveyor.h"
#include "libconveyor/conveyor_modern.hpp"
#include <vector>
#include <string>
#include <cstring>
#include <fcntl.h>
#include <cassert> // Keep for now for reference, will remove
#include <algorithm>
#include <mutex>
#include <thread>
#include <chrono>
#include <atomic>
#include <random>
#include <iostream> // Explicitly include for std::cerr and std::cout
#include <future> // For std::promise and std::future
#include "libconveyor/detail/ring_buffer.h"


// Global flag to track if any test has failed
static bool g_test_failed = false;

// Custom assertion macro
#define TEST_ASSERT(condition, message) \
    do { \
        if (!(condition)) { \
            std::cerr << "Test Failed: " << message << std::endl; \
            std::cerr << "  Condition: " << #condition << std::endl; \
            std::cerr << "  File: " << __FILE__ << ", Line: " << __LINE__ << std::endl; \
            g_test_failed = true; \
            /* In a real test framework, you might throw an exception here or jump to a cleanup point */ \
        } \
    } while(0)

// --- Mock Infrastructure ---
static std::vector<char> g_mock_storage_data;
static std::mutex g_mock_storage_mutex;

static std::atomic<bool> g_simulate_slow_write = false;
static std::atomic<bool> g_simulate_slow_read = false;
static std::chrono::milliseconds g_simulated_latency(5);

static ssize_t mock_pwrite(storage_handle_t, const void* buf, size_t count, off_t offset) {
    if (g_simulate_slow_write) {
        std::this_thread::sleep_for(g_simulated_latency);
    }
    std::lock_guard<std::mutex> lock(g_mock_storage_mutex);
    if (offset + count > g_mock_storage_data.size()) {
        g_mock_storage_data.resize(offset + count);
    }
    std::memcpy(g_mock_storage_data.data() + offset, buf, count);
    return count;
}

static std::atomic<int> g_pwrite_fail_once_counter(0);

static ssize_t mock_pwrite_fail_once(storage_handle_t handle, const void* buf, size_t count, off_t offset) {
    if (g_pwrite_fail_once_counter.fetch_add(1) == 0) {
        errno = EIO; // Simulate I/O error
        return LIBCONVEYOR_ERROR;
    }
    // After the first failure, delegate to mock_pwrite's normal behavior
    return mock_pwrite(handle, buf, count, offset);
}

static ssize_t mock_pread(storage_handle_t, void* buf, size_t count, off_t offset) {
    if (g_simulate_slow_read) {
        std::this_thread::sleep_for(g_simulated_latency);
    }
    std::lock_guard<std::mutex> lock(g_mock_storage_mutex);
    size_t bytes_to_read = 0;
    if (offset >= 0 && offset < (off_t)g_mock_storage_data.size()) {
         bytes_to_read = std::min((size_t)count, g_mock_storage_data.size() - (size_t)offset);
    }
    
    if (bytes_to_read > 0) {
        std::memcpy(buf, g_mock_storage_data.data() + offset, bytes_to_read);
    }
    return bytes_to_read;
}

static off_t g_mock_storage_pos = 0;

static off_t mock_lseek(storage_handle_t, off_t offset, int whence) {
    std::lock_guard<std::mutex> lock(g_mock_storage_mutex);
    off_t new_pos = LIBCONVEYOR_ERROR;
    if (whence == SEEK_SET) new_pos = offset;
    else if (whence == SEEK_END) new_pos = static_cast<off_t>(g_mock_storage_data.size()) + offset;
    else if (whence == SEEK_CUR) new_pos = g_mock_storage_pos + offset;
    
    if (new_pos >= 0) {
        g_mock_storage_pos = new_pos;
        return new_pos;
    }
    return LIBCONVEYOR_ERROR;
}

void reset_mock_storage() {
    std::lock_guard<std::mutex> lock(g_mock_storage_mutex);
    g_mock_storage_data.clear();
    g_mock_storage_pos = 0;
    g_simulate_slow_write = false;
    g_simulate_slow_read = false;
    g_pwrite_fail_once_counter = 0; // Reset counter for fail-once mock
}

// --- Test Cases ---

void test_create_destroy() {
    reset_mock_storage();
    storage_operations_t mock_ops = {mock_pwrite, mock_pread, mock_lseek};
    conveyor_config_t cfg = {0};
    cfg.handle = nullptr;
    cfg.flags = O_RDWR;
    cfg.ops = mock_ops;
    cfg.initial_write_size = 1024;
    cfg.initial_read_size = 1024;
    cfg.max_write_size = cfg.initial_write_size; // Use initial as max
    cfg.max_read_size = cfg.initial_read_size;  // Use initial as max
    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr");
    conveyor_destroy(conv);
}

void test_write_and_flush() {
    reset_mock_storage();
    storage_operations_t mock_ops = {mock_pwrite, mock_pread, mock_lseek};
    conveyor_config_t cfg = {0};
    cfg.handle = nullptr;
    cfg.flags = O_WRONLY;
    cfg.ops = mock_ops;
    cfg.initial_write_size = 1024;
    cfg.initial_read_size = 0;
    cfg.max_write_size = cfg.initial_write_size;
    cfg.max_read_size = cfg.initial_read_size;
    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr");

    std::string test_data = "Hello, Conveyor!";
    ssize_t bytes_written = conveyor_write(conv, test_data.c_str(), test_data.length());
    TEST_ASSERT(bytes_written == (ssize_t)test_data.length(), "conveyor_write did not write all bytes");

    conveyor_flush(conv);
    conveyor_destroy(conv);

    TEST_ASSERT(g_mock_storage_data.size() == test_data.length(), "Mock storage size mismatch after flush");
    TEST_ASSERT(std::string(g_mock_storage_data.data(), g_mock_storage_data.size()) == test_data, "Data mismatch in mock storage after flush");
}

void test_buffered_read() {
    reset_mock_storage();
    storage_operations_t mock_ops = {mock_pwrite, mock_pread, mock_lseek};
    
    std::string test_data = "This is a test of the buffered read functionality.";
    mock_pwrite(nullptr, test_data.c_str(), test_data.length(), 0);

    conveyor_config_t cfg = {0};
    cfg.handle = nullptr;
    cfg.flags = O_RDONLY;
    cfg.ops = mock_ops;
    cfg.initial_write_size = 0;
    cfg.initial_read_size = 1024;
    cfg.max_write_size = cfg.initial_write_size;
    cfg.max_read_size = cfg.initial_read_size;
    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr");
    
    std::vector<char> read_buffer(test_data.length() + 1, '\0');
    ssize_t bytes_read = conveyor_read(conv, read_buffer.data(), test_data.length());
    
    TEST_ASSERT(bytes_read == (ssize_t)test_data.length(), "conveyor_read did not read all bytes");
    TEST_ASSERT(std::string(read_buffer.data()) == test_data, "Data mismatch after buffered read");

    conveyor_destroy(conv);
}

void test_fast_write_hiding() {
    reset_mock_storage();
    g_simulate_slow_write = true;
    storage_operations_t mock_ops = {mock_pwrite, mock_pread, mock_lseek};
    
    conveyor_config_t cfg = {0};
    cfg.handle = nullptr;
    cfg.flags = O_WRONLY;
    cfg.ops = mock_ops;
    cfg.initial_write_size = 1024;
    cfg.initial_read_size = 0;
    cfg.max_write_size = cfg.initial_write_size;
    cfg.max_read_size = cfg.initial_read_size;
    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr");

    std::string test_data = "This should write instantly.";
    
    auto start_time = std::chrono::high_resolution_clock::now();
    ssize_t bytes_written = conveyor_write(conv, test_data.c_str(), test_data.length());
    auto end_time = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time);

    TEST_ASSERT(bytes_written == (ssize_t)test_data.length(), "conveyor_write did not write all bytes for fast hiding test");
    TEST_ASSERT(duration < std::chrono::milliseconds(10), "conveyor_write took too long for fast hiding");

    conveyor_destroy(conv);

    TEST_ASSERT(g_mock_storage_data.size() == test_data.length(), "Mock storage size mismatch for fast hiding test");
    TEST_ASSERT(std::string(g_mock_storage_data.data(), g_mock_storage_data.size()) == test_data, "Data mismatch for fast hiding test");
}

void test_fast_read_hiding() {
    reset_mock_storage();
    g_simulate_slow_read = true;
    storage_operations_t mock_ops = {mock_pwrite, mock_pread, mock_lseek};

    std::string test_data = "This should be read instantly from cache.";
    mock_pwrite(nullptr, test_data.c_str(), test_data.length(), 0);

    conveyor_config_t cfg = {0};
    cfg.handle = nullptr;
    cfg.flags = O_RDONLY;
    cfg.ops = mock_ops;
    cfg.initial_write_size = 0;
    cfg.initial_read_size = 1024;
    cfg.max_write_size = cfg.initial_write_size;
    cfg.max_read_size = cfg.initial_read_size;
    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr");
    
    std::this_thread::sleep_for(g_simulated_latency + std::chrono::milliseconds(50)); // Give readWorker time to pre-fill

    std::vector<char> read_buffer(test_data.length() + 1, '\0');
    
    auto start_time = std::chrono::high_resolution_clock::now();
    ssize_t bytes_read = conveyor_read(conv, read_buffer.data(), test_data.length());
    auto end_time = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time);

    TEST_ASSERT(bytes_read == (ssize_t)test_data.length(), "conveyor_read did not read all bytes for fast hiding test");
    TEST_ASSERT(duration < std::chrono::milliseconds(10), "conveyor_read took too long for fast hiding");
    TEST_ASSERT(std::string(read_buffer.data()) == test_data, "Data mismatch for fast hiding test");

    conveyor_destroy(conv);
}


void test_zero_byte_operations() {
    reset_mock_storage();
    storage_operations_t mock_ops = {mock_pwrite, mock_pread, mock_lseek};
    conveyor_config_t cfg = {0};
    cfg.handle = nullptr;
    cfg.flags = O_RDWR;
    cfg.ops = mock_ops;
    cfg.initial_write_size = 1024;
    cfg.initial_read_size = 1024;
    cfg.max_write_size = cfg.initial_write_size;
    cfg.max_read_size = cfg.initial_read_size;
    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr");
    
    ssize_t bytes_written = conveyor_write(conv, "should not be written", 0);
    TEST_ASSERT(bytes_written == 0, "conveyor_write with 0 bytes did not return 0");

    ssize_t bytes_read = conveyor_read(conv, nullptr, 0);
    TEST_ASSERT(bytes_read == 0, "conveyor_read with 0 bytes did not return 0");

    conveyor_destroy(conv);
    TEST_ASSERT(g_mock_storage_data.empty(), "Mock storage not empty after zero-byte operations");
}

void test_read_sees_unflushed_write() {
    std::cout << "DEBUG: starting test_read_sees_unflushed_write" << std::endl;
    reset_mock_storage();
    g_simulate_slow_write = true;
    storage_operations_t mock_ops = {mock_pwrite, mock_pread, mock_lseek};
    conveyor_config_t cfg = {0};
    cfg.handle = nullptr;
    cfg.flags = O_RDWR;
    cfg.ops = mock_ops;
    cfg.initial_write_size = 100;
    cfg.initial_read_size = 100;
    cfg.max_write_size = cfg.initial_write_size;
    cfg.max_read_size = cfg.initial_read_size;
    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr");

    std::string test_data = "ABCDE";
    
    ssize_t bytes_written = conveyor_write(conv, test_data.c_str(), test_data.length());
    TEST_ASSERT(bytes_written == (ssize_t)test_data.length(), "conveyor_write did not write all bytes.");

    // Seek to the beginning. This will FLUSH the write buffer.
    off_t seek_res = conveyor_lseek(conv, 0, SEEK_SET);
    TEST_ASSERT(seek_res == 0, "lseek failed");

    // The data is now in mock_storage. The read buffer should be invalidated and refilled.
    std::vector<char> read_buffer(test_data.length() + 1, '\0');
    ssize_t bytes_read = conveyor_read(conv, read_buffer.data(), test_data.length());
    
    std::string read_str(read_buffer.data(), bytes_read > 0 ? bytes_read : 0);
    TEST_ASSERT(bytes_read == (ssize_t)test_data.length(), "conveyor_read did not read all bytes. Expected " + std::to_string(test_data.length()) + ", Got " + std::to_string(bytes_read));
    TEST_ASSERT(read_str == test_data, "Data mismatch. Expected '" + test_data + "', Got '" + read_str + "'");

    conveyor_destroy(conv);
}

static std::promise<void> g_pwrite_block_promise;
static std::future<void> g_pwrite_block_future;

static ssize_t mock_pwrite_block(storage_handle_t, const void* buf, size_t count, off_t offset) {
    g_pwrite_block_future.wait(); // This will block until the promise is set
    return mock_pwrite(0, buf, count, offset); // Delegate to original mock pwrite after unblocking
}

void test_slow_backend_saturation() {
    reset_mock_storage();
    // Re-initialize promise and future for each test run
    g_pwrite_block_promise = std::promise<void>();
    g_pwrite_block_future = g_pwrite_block_promise.get_future();

    storage_operations_t mock_ops = {mock_pwrite_block, mock_pread, mock_lseek};

    const size_t write_buffer_capacity = 1024;
    const size_t item_size = 100;
    std::string item_data(item_size, 'X');

    conveyor_config_t cfg = {0};
    cfg.handle = nullptr;
    cfg.flags = O_WRONLY;
    cfg.ops = mock_ops;
    cfg.initial_write_size = write_buffer_capacity;
    cfg.initial_read_size = 0;
    cfg.max_write_size = cfg.initial_write_size;
    cfg.max_read_size = cfg.initial_read_size;
    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr");
    std::this_thread::sleep_for(std::chrono::milliseconds(100)); // Give writeWorker a chance to start

    // The first write will go to the worker and block in mock_pwrite_block
    conveyor_write(conv, item_data.c_str(), item_data.length());

    // Fill the rest of the buffer
    const size_t num_items_to_fill = (write_buffer_capacity / item_size);
    for (size_t i = 1; i < num_items_to_fill; ++i) {
        ssize_t bytes_written = conveyor_write(conv, item_data.c_str(), item_data.length());
        TEST_ASSERT(bytes_written == (ssize_t)item_data.length(), "Failed to write item " + std::to_string(i) + " to fill the buffer.");
    }

    // The next write should block and time out because the first write is blocked indefinitely
    auto start = std::chrono::high_resolution_clock::now();
    ssize_t final_write = conveyor_write(conv, item_data.c_str(), item_data.length());
    auto end = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::seconds>(end - start);

    // Assert the timeout behavior
    TEST_ASSERT(final_write == LIBCONVEYOR_ERROR, "Final write should have failed due to timeout");
    TEST_ASSERT(errno == ETIMEDOUT, "Errno should be ETIMEDOUT");
    TEST_ASSERT(duration.count() >= 29 && duration.count() < 31, "Write should have blocked for ~30 seconds");

    // Unblock the pwrite so the conveyor can be destroyed cleanly
    g_pwrite_block_promise.set_value();
    conveyor_destroy(conv);
}


static std::atomic<int> g_pwrite_alternating_counter(0);
static ssize_t mock_pwrite_alternating(storage_handle_t, const void* buf, size_t count, off_t offset) {
    g_pwrite_alternating_counter++;
    std::string data_to_write = "version" + std::to_string(g_pwrite_alternating_counter);
    if (data_to_write.length() > count) {
        data_to_write = data_to_write.substr(0, count);
    } else {
        data_to_write.resize(count, '\0');
    }
    return mock_pwrite(0, data_to_write.c_str(), count, offset);
}

static std::atomic<int> g_pread_alternating_counter(0);
static ssize_t mock_pread_alternating(storage_handle_t, void* buf, size_t count, off_t offset) {
    g_pread_alternating_counter++;
    std::string data_to_write = "version" + std::to_string(g_pread_alternating_counter);
    data_to_write.resize(count, '\0');
    std::memcpy(buf, data_to_write.c_str(), count);
    return count;
}

void test_lseek_invalidation() {
    reset_mock_storage();
    g_pread_alternating_counter = 0;
    storage_operations_t mock_ops = {mock_pwrite, mock_pread_alternating, mock_lseek};

    conveyor_config_t cfg = {0};
    cfg.handle = nullptr;
    cfg.flags = O_RDONLY;
    cfg.ops = mock_ops;
    cfg.initial_write_size = 0;
    cfg.initial_read_size = 1024;
    cfg.max_write_size = cfg.initial_write_size;
    cfg.max_read_size = cfg.initial_read_size;
    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr");

    // 1. Read the first version of the data
    char read_buf[20] = {0};
    conveyor_read(conv, read_buf, 8);
    TEST_ASSERT(std::string(read_buf) == "version1", "First read should be version1");

    // 2. Seek, which should invalidate the buffer, and read again
    memset(read_buf, 0, sizeof(read_buf));
    conveyor_lseek(conv, 0, SEEK_SET);
    conveyor_read(conv, read_buf, 8);
    TEST_ASSERT(std::string(read_buf) == "version2", "Second read should be version2");

    conveyor_destroy(conv);
}


static std::atomic<int> g_pwrite_successful_writes_counter(0);
static int g_pwrite_fail_after_n = 0;

static ssize_t mock_pwrite_fail_after_n_writes(storage_handle_t handle, const void* buf, size_t count, off_t offset) {
    if (g_pwrite_fail_after_n > 0 && g_pwrite_successful_writes_counter.load() >= g_pwrite_fail_after_n) {
        errno = EIO; // Simulate I/O error
        return LIBCONVEYOR_ERROR;
    }
    g_pwrite_successful_writes_counter++;
    return mock_pwrite(handle, buf, count, offset);
}

void test_sticky_error_propagation() {
    reset_mock_storage();
    g_simulate_slow_write = true;
    g_pwrite_successful_writes_counter = 0;
    g_pwrite_fail_after_n = 5; // Fail after 5 successful writes

    storage_operations_t mock_ops = {mock_pwrite_fail_after_n_writes, mock_pread, mock_lseek};
    conveyor_config_t cfg = {0};
    cfg.handle = nullptr;
    cfg.flags = O_WRONLY;
    cfg.ops = mock_ops;
    cfg.initial_write_size = 1024;
    cfg.initial_read_size = 0;
    cfg.max_write_size = cfg.initial_write_size;
    cfg.max_read_size = cfg.initial_read_size;
    cfg.write_chunk_size = 5;
    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr");
    
    std::string test_data = "ABCDE"; // 5 bytes

    // Perform 5 successful writes
    for (int i = 0; i < 5; ++i) {
        ssize_t bytes_written = conveyor_write(conv, test_data.c_str(), test_data.length());
        TEST_ASSERT(bytes_written == (ssize_t)test_data.length(), "Write " + std::to_string(i+1) + " should succeed");
    }

    // The 6th write will fail asynchronously in the background
    ssize_t bytes_written_6th = conveyor_write(conv, test_data.c_str(), test_data.length());
    TEST_ASSERT(bytes_written_6th == (ssize_t)test_data.length(), "6th write should be enqueued successfully");

    // Perform subsequent writes (7th, 8th). These should also be enqueued
    ssize_t bytes_written_7th = conveyor_write(conv, test_data.c_str(), test_data.length());
    TEST_ASSERT(bytes_written_7th == (ssize_t)test_data.length(), "7th write should be enqueued successfully");
    ssize_t bytes_written_8th = conveyor_write(conv, test_data.c_str(), test_data.length());
    TEST_ASSERT(bytes_written_8th == (ssize_t)test_data.length(), "8th write should be enqueued successfully");

    // Flush the conveyor, expect it to return error due to the 6th write's failure
    int flush_result = conveyor_flush(conv);
    TEST_ASSERT(flush_result == LIBCONVEYOR_ERROR, "conveyor_flush should return an error");
    TEST_ASSERT(errno == EIO, "errno should be EIO after flush");

    // Verify that the library enters a "safe state"
    errno = 0; // Clear errno
    ssize_t bytes_written_after_failure = conveyor_write(conv, test_data.c_str(), test_data.length());
    TEST_ASSERT(bytes_written_after_failure == LIBCONVEYOR_ERROR, "Write after failure should immediately return error");
    TEST_ASSERT(errno == EIO, "errno should still be EIO for subsequent writes");

    // Verify stats
    conveyor_stats_t stats;
    conveyor_get_stats(conv, &stats);
    TEST_ASSERT(stats.last_error_code == EIO, "last_error_code in stats should be EIO");

    conveyor_destroy(conv);
}


void test_write_larger_than_buffer() {
    reset_mock_storage();
    storage_operations_t mock_ops = {mock_pwrite, mock_pread, mock_lseek};
    
    conveyor_config_t cfg = {0};
    cfg.handle = nullptr;
    cfg.flags = O_WRONLY;
    cfg.ops = mock_ops;
    cfg.initial_write_size = 100;
    cfg.initial_read_size = 0;
    cfg.max_write_size = 0;
    cfg.max_read_size = 0;
    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr");

    std::string large_data(200, 'X'); // 200 bytes
    ssize_t bytes_written = conveyor_write(conv, large_data.c_str(), large_data.length());

    TEST_ASSERT(bytes_written == LIBCONVEYOR_ERROR, "Write larger than buffer should fail");
    TEST_ASSERT(errno == EMSGSIZE, "errno should be EMSGSIZE for write larger than buffer");

    conveyor_destroy(conv);
}

void test_o_append_mode() {
    reset_mock_storage();
    storage_operations_t mock_ops = {mock_pwrite, mock_pread, mock_lseek};
    
    // Write some initial data to the mock storage
    std::string initial_data = "Initial data. ";
    mock_pwrite(nullptr, initial_data.c_str(), initial_data.length(), 0);

    conveyor_config_t cfg = {0};
    cfg.handle = nullptr;
    cfg.flags = O_WRONLY | O_APPEND;
    cfg.ops = mock_ops;
    cfg.initial_write_size = 1024;
    cfg.initial_read_size = 0;
    cfg.max_write_size = cfg.initial_write_size;
    cfg.max_read_size = cfg.initial_read_size;
    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr for O_APPEND");

    std::string append_data1 = "Appended data 1. ";
    conveyor_write(conv, append_data1.c_str(), append_data1.length());

    std::string append_data2 = "Appended data 2.";
    conveyor_write(conv, append_data2.c_str(), append_data2.length());

    conveyor_flush(conv);
    conveyor_destroy(conv);

    std::string expected_data = initial_data + append_data1 + append_data2;
    TEST_ASSERT(g_mock_storage_data.size() == expected_data.length(), "O_APPEND: Mock storage size mismatch");
    TEST_ASSERT(std::string(g_mock_storage_data.data(), g_mock_storage_data.size()) == expected_data, "O_APPEND: Data mismatch in mock storage");
}

void test_clear_error() {
    reset_mock_storage();
    g_pwrite_fail_once_counter = 0;
    storage_operations_t mock_ops = {mock_pwrite_fail_once, mock_pread, mock_lseek};
    conveyor_config_t cfg = {0};
    cfg.handle = nullptr;
    cfg.flags = O_WRONLY;
    cfg.ops = mock_ops;
    cfg.initial_write_size = 1024;
    cfg.initial_read_size = 0;
    cfg.max_write_size = cfg.initial_write_size;
    cfg.max_read_size = cfg.initial_read_size;
    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr");

    std::string test_data = "some data";
    
    // This first write will fail and set the sticky error
    ssize_t bytes_written_fail = conveyor_write(conv, test_data.c_str(), test_data.length());
    // This write may or may not fail immediately depending on whether the worker has run. 
    // We need to flush to be sure the error is propagated.
    conveyor_flush(conv);

    ssize_t bytes_written_after_fail = conveyor_write(conv, test_data.c_str(), test_data.length());
    TEST_ASSERT(bytes_written_after_fail == LIBCONVEYOR_ERROR, "Write after failure should fail");
    TEST_ASSERT(errno == EIO, "errno should be EIO after failure");

    // Clear the error
    int clear_result = conveyor_clear_error(conv);
    TEST_ASSERT(clear_result == 0, "conveyor_clear_error should succeed");

    // This write should now succeed
    ssize_t bytes_written_after_clear = conveyor_write(conv, test_data.c_str(), test_data.length());
    TEST_ASSERT(bytes_written_after_clear == (ssize_t)test_data.length(), "Write after clear should succeed");

    conveyor_destroy(conv);
}

static std::promise<void> g_pread_block_promise;
static std::future<void> g_pread_block_future;

static ssize_t mock_pread_block(storage_handle_t, void* buf, size_t count, off_t offset) {
    g_pread_block_future.wait(); // This will block until the promise is set
    return mock_pread(0, buf, count, offset); // Delegate to original mock pread after unblocking
}

void test_destructor_teardown_race() {
    for (int i = 0; i < 500; ++i) {
        reset_mock_storage();
        g_pread_block_promise = std::promise<void>();
        g_pread_block_future = g_pread_block_promise.get_future();
        
        std::promise<void> read_thread_started_promise;
        std::future<void> read_thread_started_future = read_thread_started_promise.get_future();

        storage_operations_t mock_ops = {mock_pwrite, mock_pread_block, mock_lseek};

        conveyor_config_t cfg = {0};
        cfg.handle = nullptr;
        cfg.flags = O_RDONLY;
        cfg.ops = mock_ops;
        cfg.initial_write_size = 0;
        cfg.initial_read_size = 4096;
        cfg.max_write_size = cfg.initial_write_size;
        cfg.max_read_size = cfg.initial_read_size;
        conveyor_t* conv = conveyor_create(&cfg);
        TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr");

        std::thread read_thread([&]() {
            char read_buf[10];
            read_thread_started_promise.set_value();
            conveyor_read(conv, read_buf, 10);
        });

        read_thread_started_future.wait();
        // Unblock the pread so the worker thread can finish
        g_pread_block_promise.set_value();
        
        conveyor_stop(conv);
        read_thread.join();
        
        // Immediately destroy the conveyor
        conveyor_destroy(conv);
    }
}

void test_lseek_cur_zero_and_same_offset_preserve_read_ahead_buffer() {
    constexpr size_t kFileSize = 4 * 1024 * 1024; // 4 MiB
    std::vector<uint8_t> backing(kFileSize);
    for (size_t i = 0; i < kFileSize; ++i) {
        backing[i] = static_cast<uint8_t>((i * 131u + 17u) & 0xFFu);
    }

    struct CountingStorage {
        const std::vector<uint8_t>* data;
        std::atomic<int> pread_calls{0};
        std::atomic<bool> saw_unaligned_pread{false};
    } state{&backing};

    conveyor_config_t cfg{};
    cfg.handle = &state;
    cfg.flags = O_RDONLY;
    cfg.initial_read_size = 2 * 1024 * 1024;
    cfg.max_read_size = 4 * 1024 * 1024;
    cfg.read_chunk_size = 1024 * 1024; // 1 MiB prefetch chunks
    cfg.ops.pread = [](storage_handle_t h, void* buf, size_t count, off_t offset) -> ssize_t {
        auto* s = static_cast<CountingStorage*>(h);
        if (offset < 0 || static_cast<size_t>(offset) >= s->data->size()) return 0;
        s->pread_calls.fetch_add(1, std::memory_order_relaxed);
        if ((offset % (1024 * 1024)) != 0) {
            s->saw_unaligned_pread.store(true, std::memory_order_relaxed);
        }
        size_t avail = std::min(count, s->data->size() - static_cast<size_t>(offset));
        std::memcpy(buf, s->data->data() + offset, avail);
        return static_cast<ssize_t>(avail);
    };
    cfg.ops.lseek = [](storage_handle_t h, off_t offset, int whence) -> off_t {
        auto* s = static_cast<CountingStorage*>(h);
        if (whence == SEEK_END) return static_cast<off_t>(s->data->size()) + offset;
        return offset;
    };

    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr");

    errno = 0;
    TEST_ASSERT(conveyor_lseek(nullptr, 0, SEEK_CUR) == LIBCONVEYOR_ERROR, "nullptr lseek should fail");
    TEST_ASSERT(errno == EINVAL, "nullptr lseek should set EINVAL");

    errno = 0;
    TEST_ASSERT(conveyor_lseek(conv, -1, SEEK_SET) == LIBCONVEYOR_ERROR, "negative SEEK_SET should fail");
    TEST_ASSERT(errno == EINVAL, "negative SEEK_SET should set EINVAL");

    // Simulate iRODS rsDataObjRead calling lseek(0, SEEK_CUR) (and same-offset SEEK_SET) before EVERY 64 KiB read across 1 MiB:
    std::vector<uint8_t> chunk(64 * 1024);
    for (size_t off = 0; off < 1024 * 1024; off += chunk.size()) {
        TEST_ASSERT(conveyor_lseek(conv, 0, SEEK_CUR) == static_cast<off_t>(off),
                    "SEEK_CUR 0 returned unexpected offset");
        TEST_ASSERT(conveyor_lseek(conv, static_cast<off_t>(off), SEEK_SET) == static_cast<off_t>(off),
                    "same-offset SEEK_SET returned unexpected offset");
        ssize_t n = conveyor_read(conv, chunk.data(), chunk.size());
        TEST_ASSERT(n == static_cast<ssize_t>(chunk.size()), "conveyor_read short read");
        TEST_ASSERT(std::memcmp(chunk.data(), backing.data() + off, chunk.size()) == 0,
                    "conveyor_read data mismatch");
    }

    // With 1 MiB read_chunk_size, 16 reads of 64 KiB + lseek(0, SEEK_CUR) MUST NOT trigger 16 preads!
    // At most initial synchronous read + 1-2 background prefetches (<= 4 total preads vs >= 16 if wiped).
    TEST_ASSERT(state.pread_calls.load() <= 4,
                "Expected <= 4 pread calls across 1 MiB sequential read with SEEK_CUR(0), got " +
                    std::to_string(state.pread_calls.load()));

    // Also test forward skip within already-prefetched window [1 MiB .. 2 MiB):
    TEST_ASSERT(conveyor_lseek(conv, 1024 * 1024 + 32768, SEEK_SET) == static_cast<off_t>(1024 * 1024 + 32768),
                "forward in-window SEEK_SET failed");
    TEST_ASSERT(conveyor_read(conv, chunk.data(), 32768) == 32768, "post-skip read size mismatch");
    TEST_ASSERT(std::memcmp(chunk.data(), backing.data() + 1024 * 1024 + 32768, 32768) == 0,
                "post-skip read data mismatch");

    // Second forward skip strictly inside already-committed [1 MiB + 64 KiB .. 2 MiB) window:
    TEST_ASSERT(conveyor_lseek(conv, 1024 * 1024 + 98304, SEEK_SET) == static_cast<off_t>(1024 * 1024 + 98304),
                "second forward in-window SEEK_SET failed");
    TEST_ASSERT(conveyor_read(conv, chunk.data(), 32768) == 32768, "second post-skip read size mismatch");
    TEST_ASSERT(std::memcmp(chunk.data(), backing.data() + 1024 * 1024 + 98304, 32768) == 0,
                "second post-skip read data mismatch");

    TEST_ASSERT(!state.saw_unaligned_pread.load(),
                "Forward skip inside prefetched window invalidated buffer and caused unaligned pread");
    TEST_ASSERT(state.pread_calls.load() <= 4,
                "Forward skip inside prefetched window triggered unexpected preads: total=" +
                    std::to_string(state.pread_calls.load()));

    // Negative relative seek past 0 should fail cleanly without corrupting current offset
    errno = 0;
    TEST_ASSERT(conveyor_lseek(conv, -10 * 1024 * 1024, SEEK_CUR) == LIBCONVEYOR_ERROR,
                "negative result SEEK_CUR should fail");
    TEST_ASSERT(errno == EINVAL, "negative result SEEK_CUR should set EINVAL");

    conveyor_destroy(conv);
}

void test_lseek_rdwr_write_invalidation_and_coalescing() {
    struct RdwrStorage {
        std::vector<uint8_t> data;
        std::mutex mx;
        std::atomic<int> pwrite_calls{0};
    } st;
    st.data.assign(128 * 1024, 'A');

    conveyor_config_t cfg{};
    cfg.handle = &st;
    cfg.flags = O_RDWR;
    cfg.initial_write_size = 512 * 1024;
    cfg.max_write_size = 512 * 1024;
    cfg.write_chunk_size = 256 * 1024;
    cfg.initial_read_size = 128 * 1024;
    cfg.max_read_size = 128 * 1024;
    cfg.read_chunk_size = 64 * 1024;
    cfg.ops.pread = [](storage_handle_t h, void* buf, size_t count, off_t offset) -> ssize_t {
        auto* s = static_cast<RdwrStorage*>(h);
        std::lock_guard<std::mutex> lk(s->mx);
        if (offset < 0 || static_cast<size_t>(offset) >= s->data.size()) return 0;
        size_t avail = std::min(count, s->data.size() - static_cast<size_t>(offset));
        std::memcpy(buf, s->data.data() + offset, avail);
        return static_cast<ssize_t>(avail);
    };
    cfg.ops.pwrite = [](storage_handle_t h, const void* buf, size_t count, off_t offset) -> ssize_t {
        auto* s = static_cast<RdwrStorage*>(h);
        s->pwrite_calls.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(s->mx);
        if (static_cast<size_t>(offset) + count > s->data.size()) {
            s->data.resize(static_cast<size_t>(offset) + count);
        }
        std::memcpy(s->data.data() + offset, buf, count);
        return static_cast<ssize_t>(count);
    };
    cfg.ops.lseek = [](storage_handle_t h, off_t offset, int whence) -> off_t {
        auto* s = static_cast<RdwrStorage*>(h);
        std::lock_guard<std::mutex> lk(s->mx);
        if (whence == SEEK_END) return static_cast<off_t>(s->data.size()) + offset;
        return offset;
    };

    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create failed for O_RDWR");

    // 1. Read first 512 bytes so [0..64 KiB) is prefetched in read_buffer
    std::vector<char> rbuf(1024, 0);
    TEST_ASSERT(conveyor_read(conv, rbuf.data(), 512) == 512, "initial O_RDWR read failed");
    TEST_ASSERT(rbuf[0] == 'A' && rbuf[511] == 'A', "initial O_RDWR read content mismatch");

    // 2. Write 4 x 1024-byte chunks starting at offset 512, calling lseek(0, SEEK_CUR) between writes
    std::vector<char> wbuf(1024, 'W');
    for (int i = 0; i < 4; ++i) {
        TEST_ASSERT(conveyor_write(conv, wbuf.data(), wbuf.size()) == static_cast<ssize_t>(wbuf.size()),
                    "O_RDWR write failed");
        off_t expected_pos = 512 + static_cast<off_t>((i + 1) * wbuf.size());
        TEST_ASSERT(conveyor_lseek(conv, 0, SEEK_CUR) == expected_pos,
                    "SEEK_CUR(0) after write returned wrong offset");
    }

    // Flush so the segment leaves pending_segments and lands in backing storage
    TEST_ASSERT(conveyor_flush(conv) == 0, "O_RDWR flush failed");
    TEST_ASSERT(st.pwrite_calls.load() == 1,
                "SEEK_CUR(0) between contiguous writes should not split segment; pwrite_calls=" +
                    std::to_string(st.pwrite_calls.load()));

    // 3. Seek back into [1024..2048) (which WAS inside the pre-write prefetched window!) and read:
    //    must observe freshly flushed 'W' bytes, never stale pre-write 'A' bytes!
    TEST_ASSERT(conveyor_lseek(conv, 1024, SEEK_SET) == 1024, "SEEK_SET to 1024 failed");
    std::fill(rbuf.begin(), rbuf.end(), 0);
    TEST_ASSERT(conveyor_read(conv, rbuf.data(), 1024) == 1024, "read after flushed overwrite failed");
    TEST_ASSERT(std::memcmp(rbuf.data(), wbuf.data(), 1024) == 0,
                "Read returned stale pre-write data instead of flushed overwrite");

    conveyor_destroy(conv);
}

void test_get_last_error_does_not_reset_telemetry_counters() {
    struct FailOrOkStorage {
        bool fail = false;
    } st;

    conveyor_config_t cfg{};
    cfg.handle = &st;
    cfg.flags = O_WRONLY;
    cfg.initial_write_size = 1024 * 1024;
    cfg.max_write_size = 2 * 1024 * 1024;
    cfg.write_chunk_size = 256 * 1024;
    cfg.ops.pwrite = [](storage_handle_t h, const void*, size_t count, off_t) -> ssize_t {
        auto* s = static_cast<FailOrOkStorage*>(h);
        if (s->fail) {
            errno = EIO;
            return -1;
        }
        return static_cast<ssize_t>(count);
    };

    conveyor_t* conv = conveyor_create(&cfg);
    TEST_ASSERT(conv != nullptr, "conveyor_create returned nullptr");

    errno = 0;
    TEST_ASSERT(conveyor_get_last_error(nullptr) == LIBCONVEYOR_ERROR,
                "conveyor_get_last_error(nullptr) should return LIBCONVEYOR_ERROR");
    TEST_ASSERT(errno == EINVAL, "conveyor_get_last_error(nullptr) should set errno = EINVAL");
    TEST_ASSERT(conveyor_get_last_error(conv) == 0, "Healthy conveyor should report 0 error");

    std::vector<char> payload(128 * 1024, 'x');
    TEST_ASSERT(conveyor_write(conv, payload.data(), payload.size()) == static_cast<ssize_t>(payload.size()),
                "conveyor_write failed");
    TEST_ASSERT(conveyor_flush(conv) == 0, "conveyor_flush failed");

    // Calling conveyor_get_last_error MUST NOT zero bytes_written in conveyor_get_stats!
    TEST_ASSERT(conveyor_get_last_error(conv) == 0, "Healthy conveyor after flush should report 0");
    conveyor_stats_t stats{};
    TEST_ASSERT(conveyor_get_stats(conv, &stats) == 0, "conveyor_get_stats failed");
    TEST_ASSERT(stats.bytes_written == payload.size(),
                "conveyor_get_last_error must not reset bytes_written telemetry counter");

    // Now inject an EIO error and verify conveyor_get_last_error reports EIO:
    st.fail = true;
    TEST_ASSERT(conveyor_write(conv, payload.data(), payload.size()) == static_cast<ssize_t>(payload.size()),
                "buffered write before flush should succeed");
    TEST_ASSERT(conveyor_flush(conv) == LIBCONVEYOR_ERROR, "flush should fail with EIO");
    TEST_ASSERT(conveyor_get_last_error(conv) == EIO, "conveyor_get_last_error should report EIO");

    TEST_ASSERT(conveyor_clear_error(conv) == 0, "conveyor_clear_error failed");
    TEST_ASSERT(conveyor_get_last_error(conv) == 0, "conveyor_get_last_error should be 0 after clear_error");

    conveyor_destroy(conv);

    // Also verify libconveyor::v2::Conveyor::last_error() wrapper
    st.fail = false;
    libconveyor::v2::Config cfg_v2{};
    cfg_v2.handle = &st;
    cfg_v2.open_flags = O_WRONLY;
    cfg_v2.write_capacity = 512 * 1024;
    cfg_v2.read_capacity = 0;
    cfg_v2.ops.pwrite = cfg.ops.pwrite;

    auto res = libconveyor::v2::Conveyor::create(cfg_v2);
    TEST_ASSERT(res.has_value(), "v2::Conveyor::create failed");
    libconveyor::v2::Conveyor v2_conv = std::move(res.value());
    libconveyor::v2::Conveyor moved_to = std::move(v2_conv);
    TEST_ASSERT(v2_conv.last_error() == LIBCONVEYOR_ERROR,
                "Moved-from v2::Conveyor::last_error() should return LIBCONVEYOR_ERROR");
    TEST_ASSERT(moved_to.last_error() == 0, "Healthy v2::Conveyor::last_error() should return 0");

    auto w_res = moved_to.write(payload);
    TEST_ASSERT(w_res.has_value() && w_res.value() == payload.size(), "v2::Conveyor::write failed");
    TEST_ASSERT(moved_to.flush().has_value(), "v2::Conveyor::flush failed");
    TEST_ASSERT(moved_to.last_error() == 0, "Healthy v2::Conveyor::last_error() after flush should return 0");
    TEST_ASSERT(moved_to.stats().bytes_written == payload.size(),
                "v2::Conveyor::last_error() must not zero stats().bytes_written");

    st.fail = true;
    TEST_ASSERT(moved_to.write(payload).has_value(), "v2::Conveyor buffered write failed");
    TEST_ASSERT(!moved_to.flush().has_value(), "v2::Conveyor::flush should fail on EIO");
    TEST_ASSERT(moved_to.last_error() == EIO, "v2::Conveyor::last_error() should return EIO");
}


int main(int argc, char **argv) {
    test_create_destroy();
    test_write_and_flush();
    test_buffered_read();
    test_fast_write_hiding();
    test_fast_read_hiding();
    test_zero_byte_operations();
    test_write_larger_than_buffer();
    test_read_sees_unflushed_write();
//    test_slow_backend_saturation();
    test_lseek_invalidation();
    test_o_append_mode();
    test_sticky_error_propagation();
    test_clear_error();
    test_destructor_teardown_race();
    test_lseek_cur_zero_and_same_offset_preserve_read_ahead_buffer();
    test_lseek_rdwr_write_invalidation_and_coalescing();
    test_get_last_error_does_not_reset_telemetry_counters();

    if (g_test_failed) {
        std::cerr << "!!! One or more tests FAILED !!!" << std::endl;
        return 1;
    } else {
        std::cout << "All tests passed!" << std::endl;
        return 0;
    }
}
