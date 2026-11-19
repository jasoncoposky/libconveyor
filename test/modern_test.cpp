#include <gtest/gtest.h>
#include "mock_storage.hpp"
#include "libconveyor/conveyor_modern.hpp"

TEST(ModernApiTest, VectorWriteAndRead) {
    MockStorage mock(4096);
    auto ops = mock.get_ops();
    
    libconveyor::v2::Config cfg;
    cfg.handle = (storage_handle_t)&mock;
    cfg.ops = ops;
    
    // 1. Factory
    auto res = libconveyor::v2::Conveyor::create(cfg);
    ASSERT_TRUE(res);
    auto conveyor = std::move(res.value());
    
    // 2. Vector Write
    std::vector<int> numbers = {1, 2, 3, 4};
    auto write_res = conveyor.write(numbers);
    ASSERT_TRUE(write_res);
    ASSERT_EQ(write_res.value(), 4 * sizeof(int));
    
    conveyor.flush();
    
    // 3. Verify Mock
    int* mock_ints = reinterpret_cast<int*>(mock.data.data());
    EXPECT_EQ(mock_ints[0], 1);
    EXPECT_EQ(mock_ints[3], 4);
    
    // 4. Seek
    auto seek_res = conveyor.seek(0);
    ASSERT_TRUE(seek_res);
    
    // 5. Vector Read
    std::vector<int> read_back(4);
    auto read_res = conveyor.read(read_back);
    ASSERT_TRUE(read_res);
    EXPECT_EQ(read_back[0], 1);
    EXPECT_EQ(read_back[3], 4);
}

TEST(ModernApiTest, ZeroCopyReadViewStreaming) {
    const size_t total_bytes = 256 * 1024;
    MockStorage mock(total_bytes);
    for (size_t i = 0; i < total_bytes; ++i) {
        mock.data[i] = static_cast<char>((i * 31) & 0xFF);
    }

    libconveyor::v2::Config cfg;
    cfg.handle = (storage_handle_t)&mock;
    cfg.ops = mock.get_ops();
    cfg.open_flags = O_RDONLY;
    cfg.write_capacity = 0;
    cfg.read_capacity = 32 * 1024; // Small ring to force multiple wraparounds
    cfg.max_read_capacity = 64 * 1024;

    auto res = libconveyor::v2::Conveyor::create(cfg);
    ASSERT_TRUE(res);
    auto conv = std::move(res.value());

    std::vector<uint8_t> streamed;
    streamed.reserve(total_bytes);

    while (true) {
        auto view_res = conv.peek(16 * 1024);
        ASSERT_TRUE(view_res);
        auto view = std::move(view_res.value());
        if (view.empty()) break; // EOF

        auto sp = view.span();
        // Test partial consume on first chunk, full consume on subsequent chunks
        size_t take = streamed.empty() ? std::min<size_t>(1000, sp.size()) : sp.size();
        streamed.insert(streamed.end(), sp.data(), sp.data() + take);
        view.consume(take);
    }

    ASSERT_EQ(streamed.size(), total_bytes);
    EXPECT_EQ(std::memcmp(streamed.data(), mock.data.data(), total_bytes), 0);
}

TEST(ModernApiTest, ZeroCopyReadViewSnoopAndAutoRelease) {
    MockStorage mock(65536);
    libconveyor::v2::Config cfg;
    cfg.handle = (storage_handle_t)&mock;
    cfg.ops = mock.get_ops();
    cfg.open_flags = O_RDWR;
    cfg.write_capacity = 64 * 1024;
    cfg.read_capacity = 64 * 1024;

    auto res = libconveyor::v2::Conveyor::create(cfg);
    ASSERT_TRUE(res);
    auto conv = std::move(res.value());

    std::string payload = "ZeroCopySnoopPayload_1234567890";
    ASSERT_TRUE(conv.write(payload));
    ASSERT_TRUE(conv.seek(0));

    // Peek without consuming (RAII destructor should auto-release pin without advancing cursor)
    {
        auto v_res = conv.peek(payload.size());
        ASSERT_TRUE(v_res);
        auto view = std::move(v_res.value());
        ASSERT_EQ(view.size(), payload.size());
        EXPECT_EQ(std::memcmp(view.data(), payload.data(), payload.size()), 0);
        // Let view go out of scope without consume()
    }

    // Next peek must still see the same bytes at offset 0
    {
        auto v_res = conv.peek(payload.size());
        ASSERT_TRUE(v_res);
        auto view = std::move(v_res.value());
        ASSERT_EQ(view.size(), payload.size());
        EXPECT_EQ(std::memcmp(view.data(), payload.data(), payload.size()), 0);
        view.consume_all();
    }
}
