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
    // Cache admission: verify a fully downloaded temp file against the
    // expected SHA-256, fsync, atomically rename into audio/, index it.
    Result<std::string> admit_file(const std::string& temp_path,
                                   const std::string& expected_sha256,
                                   uint64_t expected_size);
    std::filesystem::path temp_path_for(const std::string& token) const;
    std::filesystem::path final_path_for(const std::string& sha256) const;
private:
    std::filesystem::path root_;
    sqlite3* db_ = nullptr;
    mutable std::mutex mutex_;
    std::atomic<uint64_t> limit_{2ULL * 1024 * 1024 * 1024};
    bool exec_sql(const char* sql);
    void touch_locked(const std::string& sha256);
    uint64_t usage_locked() const;
};
}  // namespace lollypop
