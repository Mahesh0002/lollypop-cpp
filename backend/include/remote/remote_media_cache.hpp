#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include <sqlite3.h>
#include "remote/remote_error.hpp"
namespace lollypop {
// [NEW] Dedicated remote media cache (spec 8). Complete files only, keyed by
// SHA-256. Deliberately separate from the artwork/lyrics CacheManager.
struct EvictResult {
    uint64_t freed_bytes = 0;
    int entries_removed = 0;
};
class RemoteMediaCache {
public:
    explicit RemoteMediaCache(std::filesystem::path root);
    ~RemoteMediaCache();
    RemoteMediaCache(const RemoteMediaCache&) = delete;
    RemoteMediaCache& operator=(const RemoteMediaCache&) = delete;
    bool initialize();
    void shutdown();
    void set_cache_limit(uint64_t bytes);
    uint64_t cache_limit() const { return limit_.load(); }
    uint64_t get_cache_usage() const;
    uint64_t get_cached_size(const std::string& sha256) const;
    bool is_cached(const std::string& sha256) const;
    std::optional<std::string> cached_path(const std::string& sha256) const;
    bool pin(const std::string& sha256, const std::string& reason, const std::string& owner);
    bool unpin(const std::string& sha256, const std::string& reason, const std::string& owner);
    bool is_pinned(const std::string& sha256) const;
    EvictResult evict();
    // Evict entries whose expires_at is in the past (TTL-based expiry).
    EvictResult evict_expired();
    // Default TTL in seconds applied to newly admitted entries (0 = no TTL).
    // Spec: 7 days = 604800 seconds provisional.
    void set_ttl_seconds(int64_t ttl_seconds);
    int64_t ttl_seconds() const { return ttl_seconds_.load(); }
    // Per-entry TTL override (0 = clear override / use default).
    void set_entry_ttl(const std::string& sha256, int64_t ttl_seconds);
    // Cache admission: verify a fully downloaded temp file against the
    // expected SHA-256, fsync, atomically rename into audio/, index it.
    Result<std::string> admit_file(const std::string& temp_path,
                                   const std::string& expected_sha256,
                                   uint64_t expected_size,
                                   int64_t ttl_seconds = -1);
    std::filesystem::path temp_path_for(const std::string& token) const;
    std::filesystem::path final_path_for(const std::string& sha256) const;
private:
    std::filesystem::path root_;
    sqlite3* db_ = nullptr;
    mutable std::mutex mutex_;
    std::atomic<uint64_t> limit_{2ULL * 1024 * 1024 * 1024};
    std::atomic<int64_t> ttl_seconds_{604800};  // 7 days provisional (spec 7.8)
    bool exec_sql(const char* sql);
    void touch_locked(const std::string& sha256);
    uint64_t usage_locked() const;
    // Migrate an existing cache DB to add TTL columns if missing.
    bool migrate_ttl_columns_locked();
    EvictResult evict_expired_locked();
};
}  // namespace lollypop
