/**
 * Lollypop C++ - Remote Media RAM Cache Tests
 * Tests the bounded 192 MiB chunk cache: put/get, priority-window eviction,
 * LRU eviction, per-content eviction, and budget enforcement.
 */

#include <gtest/gtest.h>
#include "remote/remote_media_ram_cache.hpp"

#include <cstring>
#include <string>
#include <vector>

using namespace lollypop;

static std::vector<uint8_t> make_chunk(uint8_t byte, size_t size) {
    std::vector<uint8_t> data(size, byte);
    return data;
}

class RamCacheTest : public ::testing::Test {
protected:
    // Small cache: 4 chunks of 256 bytes = 1 KiB budget (plus overhead).
    RemoteMediaRamCache cache{1024, 256};
};

TEST_F(RamCacheTest, PutAndGet) {
    auto data = make_chunk(0x42, 100);
    EXPECT_TRUE(cache.put("track-a", 0, std::move(data)));

    auto got = cache.get("track-a", 0);
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(got->content_id, "track-a");
    EXPECT_EQ(got->chunk_index, 0u);
    EXPECT_EQ(got->data[0], 0x42);
    EXPECT_EQ(got->data.size(), 100u);
}

TEST_F(RamCacheTest, GetMissingIsMiss) {
    auto got = cache.get("track-a", 0);
    EXPECT_FALSE(got.has_value());
}

TEST_F(RamCacheTest, OverwriteUpdates) {
    auto data1 = make_chunk(0x01, 50);
    cache.put("track-a", 0, std::move(data1));
    auto data2 = make_chunk(0x02, 60);
    cache.put("track-a", 0, std::move(data2));

    auto got = cache.get("track-a", 0);
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(got->data[0], 0x02);
    EXPECT_EQ(got->data.size(), 60u);
}

TEST_F(RamCacheTest, LRUEvictionRespectsBudget) {
    // Fill the cache with several chunks until eviction starts.
    std::vector<std::string> ids;
    for (int i = 0; i < 10; ++i) {
        std::string id = "track-" + std::to_string(i);
        ids.push_back(id);
        cache.put(id, 0, make_chunk(static_cast<uint8_t>(i), 200));
    }

    // At least some should have been evicted to stay under budget.
    auto stats = cache.stats();
    EXPECT_LE(stats.bytes_used, stats.bytes_limit);
    // Not all 10 can fit in 1 KiB with 200-byte chunks + overhead.
    EXPECT_LT(cache.chunk_count(), 10u);
}

TEST_F(RamCacheTest, LRUOrderPreservesRecentlyUsed) {
    // Put 3 chunks that just barely exceed budget; the first put should be
    // evicted, but if we re-get it before adding more, it should survive.
    cache.put("a", 0, make_chunk(0x01, 300));
    cache.put("b", 0, make_chunk(0x02, 300));
    // "a" was LRU; accessing it makes it MRU.
    auto got_a = cache.get("a", 0);
    ASSERT_TRUE(got_a.has_value());
    cache.put("c", 0, make_chunk(0x03, 300));

    // "b" should be evicted (LRU), "a" and "c" should remain.
    EXPECT_TRUE(cache.get("a", 0).has_value());
    EXPECT_FALSE(cache.get("b", 0).has_value());
    EXPECT_TRUE(cache.get("c", 0).has_value());
}

TEST_F(RamCacheTest, EvictContentRemovesAllChunks) {
    cache.put("track-a", 0, make_chunk(0x01, 100));
    cache.put("track-a", 1, make_chunk(0x02, 100));
    cache.put("track-b", 0, make_chunk(0x03, 100));

    cache.evict_content("track-a");

    EXPECT_FALSE(cache.get("track-a", 0).has_value());
    EXPECT_FALSE(cache.get("track-a", 1).has_value());
    EXPECT_TRUE(cache.get("track-b", 0).has_value());
}

TEST_F(RamCacheTest, ChunkLargerThanLimitNotCached) {
    // 2 MiB chunk in a 1 KiB cache must not be stored.
    bool ok = cache.put("big", 0, make_chunk(0x00, 2 * 1024 * 1024));
    EXPECT_FALSE(ok);
    EXPECT_FALSE(cache.get("big", 0).has_value());
}

TEST_F(RamCacheTest, StatsAreMonotonic) {
    auto s1 = cache.stats();
    cache.put("x", 0, make_chunk(0x01, 50));
    auto s2 = cache.stats();
    EXPECT_GE(s2.bytes_used, s1.bytes_used);
    EXPECT_GE(s2.chunks_cached, s1.chunks_cached);
}

TEST_F(RamCacheTest, DefaultLimitIs192MiB) {
    RemoteMediaRamCache default_cache;
    EXPECT_EQ(default_cache.limit_bytes(), 192ULL * 1024 * 1024);
}

TEST_F(RamCacheTest, PriorityWindowEvictsOutsideWindowImmediately) {
    cache.put("current", 0, make_chunk(0x01, 100));
    cache.put("next", 0, make_chunk(0x02, 100));
    cache.put("next-next", 0, make_chunk(0x03, 100));

    cache.set_priority_window({"next", "next-next"});

    EXPECT_FALSE(cache.get("current", 0).has_value());
    EXPECT_TRUE(cache.get("next", 0).has_value());
    EXPECT_TRUE(cache.get("next-next", 0).has_value());
    EXPECT_LE(cache.stats().bytes_used, cache.stats().bytes_limit);
}

TEST_F(RamCacheTest, PriorityWindowRejectsOutOfWindowPuts) {
    cache.set_priority_window({"current", "next", "next-next"});

    EXPECT_TRUE(cache.put("current", 0, make_chunk(0x01, 100)));
    EXPECT_TRUE(cache.put("next", 0, make_chunk(0x02, 100)));
    EXPECT_TRUE(cache.put("next-next", 0, make_chunk(0x03, 100)));
    EXPECT_FALSE(cache.put("previous", 0, make_chunk(0x04, 100)));
    EXPECT_FALSE(cache.get("previous", 0).has_value());
    EXPECT_EQ(cache.chunk_count(), 3u);
}

TEST_F(RamCacheTest, EmptyWindowClearsAllChunks) {
    cache.put("current", 0, make_chunk(0x01, 100));
    cache.put("next", 0, make_chunk(0x02, 100));

    cache.set_priority_window({});

    EXPECT_EQ(cache.chunk_count(), 0u);
    EXPECT_EQ(cache.stats().bytes_used, 0u);
}

TEST_F(RamCacheTest, PriorityEvictionKeepsCurrentSongLongest) {
    // 3 chunks of 300 + 64 overhead = 1092 bytes per chunk; budget fits 3.
    RemoteMediaRamCache small{1000, 256};
    small.set_priority_window({"current", "next", "next-next"});
    // Add out-of-window chunk first; it must not consume the budget.
    EXPECT_FALSE(small.put("previous", 0, make_chunk(0x00, 300)));

    // Fill with next-next chunks first, then next, then current.
    for (size_t i = 0; i < 4; ++i) {
        small.put("next-next", i, make_chunk(0x30, 300));
    }
    for (size_t i = 0; i < 4; ++i) {
        small.put("next", i, make_chunk(0x20, 300));
    }
    for (size_t i = 0; i < 4; ++i) {
        small.put("current", i, make_chunk(0x10, 300));
    }

    // Current (rank 0) survives; lowest priority (next-next) loses chunks.
    EXPECT_TRUE(small.get("current", 3).has_value());
    EXPECT_FALSE(small.get("next-next", 0).has_value());
    EXPECT_LE(small.stats().bytes_used, small.stats().bytes_limit);
}

TEST_F(RamCacheTest, OverwriteWithLargerChunkEvictsWithoutLivelock) {
    RemoteMediaRamCache small{500, 256};
    small.put("a", 0, make_chunk(0x01, 100));
    small.put("b", 0, make_chunk(0x02, 100));
    small.put("c", 0, make_chunk(0x03, 100));

    // Growing an existing chunk to 400 + 64 bytes must evict others and
    // keep the overwritten chunk itself intact (no self-eviction loop).
    EXPECT_TRUE(small.put("b", 0, make_chunk(0x04, 400)));
    auto got = small.get("b", 0);
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(got->data[0], 0x04);
    EXPECT_EQ(got->data.size(), 400u);
    EXPECT_LE(small.stats().bytes_used, small.stats().bytes_limit);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
