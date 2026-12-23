/**
 * Lollypop C++ - Remote Media Disk Cache TTL Tests
 * Tests TTL/expiry behaviour of RemoteMediaCache (spec 7.8).
 */

#include <gtest/gtest.h>
#include "remote/remote_media_cache.hpp"
#include "remote/remote_util.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

using namespace lollypop;

class DiskCacheTest : public ::testing::Test {
protected:
    std::filesystem::path tmp_dir;

    void SetUp() override {
        tmp_dir = std::filesystem::temp_directory_path() /
                  ("lollypop-cache-test-" + std::to_string(std::time(nullptr)));
        std::filesystem::create_directories(tmp_dir);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
    }

    // Admit a small file into the cache and return its sha256.
    std::string admit_test_file(RemoteMediaCache& cache, const char* content,
                                int64_t ttl_seconds = -1) {
        auto temp = tmp_dir / "test.part";
        std::ofstream out(temp, std::ios::binary);
        out.write(content, static_cast<std::streamsize>(std::strlen(content)));
        out.close();
        std::string sha = sha256_of_file(temp.string());
        auto res = cache.admit_file(temp.string(), sha,
                                    static_cast<uint64_t>(std::strlen(content)),
                                    ttl_seconds);
        if (!res.value.has_value()) {
            std::cerr << res.error.message << std::endl;
        }
        EXPECT_TRUE(res.value.has_value());
        return sha;
    }
};

TEST_F(DiskCacheTest, AdmitAndIsCached) {
    RemoteMediaCache cache(tmp_dir);
    ASSERT_TRUE(cache.initialize());

    std::string sha = admit_test_file(cache, "hello world");
    EXPECT_TRUE(cache.is_cached(sha));
    EXPECT_GT(cache.get_cache_usage(), 0u);
}

TEST_F(DiskCacheTest, EntryTTLExpiry) {
    RemoteMediaCache cache(tmp_dir);
    ASSERT_TRUE(cache.initialize());

    std::string sha = admit_test_file(cache, "ttl track", 1); // 1 second TTL
    EXPECT_TRUE(cache.is_cached(sha));

    // Force expiry by setting entry TTL to a past time.
    cache.set_entry_ttl(sha, -1);
    EXPECT_FALSE(cache.is_cached(sha));
}

TEST_F(DiskCacheTest, DefaultTTLNotExpiredImmediately) {
    RemoteMediaCache cache(tmp_dir);
    ASSERT_TRUE(cache.initialize());
    // Default TTL is 7 days; freshly admitted entry must not be expired.
    std::string sha = admit_test_file(cache, "default ttl track");
    EXPECT_TRUE(cache.is_cached(sha));
}

TEST_F(DiskCacheTest, EvictExpiredRemovesEntries) {
    RemoteMediaCache cache(tmp_dir);
    ASSERT_TRUE(cache.initialize());

    std::string sha1 = admit_test_file(cache, "expire me", 1);
    std::string sha2 = admit_test_file(cache, "keep me", -1); // no TTL

    cache.set_entry_ttl(sha1, -1); // expire immediately
    EXPECT_TRUE(cache.is_cached(sha2));

    EvictResult r = cache.evict_expired();
    EXPECT_GE(r.entries_removed, 1);

    EXPECT_FALSE(cache.is_cached(sha1));
    EXPECT_TRUE(cache.is_cached(sha2));
}

TEST_F(DiskCacheTest, SetTTLSeconds) {
    RemoteMediaCache cache(tmp_dir);
    ASSERT_TRUE(cache.initialize());
    cache.set_ttl_seconds(3600);
    EXPECT_EQ(cache.ttl_seconds(), 3600);
}

TEST_F(DiskCacheTest, EvictRespectsLimit) {
    RemoteMediaCache cache(tmp_dir);
    ASSERT_TRUE(cache.initialize());
    cache.set_ttl_seconds(0);  // no TTL so entries aren't expired away

    admit_test_file(cache, "small track one two three four five six");
    admit_test_file(cache, "another track seven eight nine ten");

    // Now impose a tiny limit; both files exceed it, so eviction must fire.
    cache.set_cache_limit(20);

    EvictResult r = cache.evict();
    EXPECT_GE(r.entries_removed, 1);
    EXPECT_LE(cache.get_cache_usage(), cache.cache_limit());
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
