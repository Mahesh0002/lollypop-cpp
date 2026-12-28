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

// Kind of cached content. Audio and artwork share one sqlite index but are
// tracked separately so that disabling/filling audio storage never wipes
// artwork, and artwork keeps its own eviction budget.
enum class Kind { Audio = 0, Artwork = 1 };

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
    void set_artwork_limit(uint64_t bytes);
    uint64_t artwork_limit() const { return artwork_limit_.load(); }
    uint64_t get_cache_usage() const;
    uint64_t get_cached_size(const std::string& sha256) const;
    bool is_cached(const std::string& sha256) const;
    std::optional<std::string> cached_path(const std::string& sha256) const;
    bool pin(const std::string& sha256, const std::string& reason, const std::string& owner);
    bool unpin(const std::string& sha256, const std::string& reason, const std::string& owner);
    bool is_pinned(const std::string& sha256) const;
    EvictResult evict();
    // Evict expired entries plus LRU entries of one kind over its own limit.
    EvictResult evict(Kind kind);
    // Evict entries whose expires_at is in the past (TTL-based expiry).
    EvictResult evict_expired();
    // Default TTL in seconds applied to newly admitted entries (0 = no TTL).
    // Spec: 7 days = 604800 seconds provisional.
    void set_ttl_seconds(int64_t ttl_seconds);
    int64_t ttl_seconds() const { return ttl_seconds_.load(); }
    // Per-entry TTL override (0 = clear override / use default).
    void set_entry_ttl(const std::string& sha256, int64_t ttl_seconds);
    // Cache admission: verify a fully downloaded temp file against the
    // expected SHA-256, fsync, atomically rename into the kind-specific
    // subfolder (audio/ or artwork/), index it. For artwork, `ext` selects
    // the stored extension (default ".jpg"); it must be an allowlisted image
    // extension accepted by artwork_path_for().
    Result<std::string> admit_file(const std::string& temp_path,
                                   const std::string& expected_sha256,
                                   uint64_t expected_size,
                                   int64_t ttl_seconds = -1,
                                   Kind kind = Kind::Audio,
                                   const std::string& ext = "");
    // Content-addressed path for a cached file. For artwork this lives under
    // root/artwork/<sha256>.<ext>; for audio under root/audio/<sha256>.flac.
    // The path is deterministic, but cache.sqlite is the source of truth for
    // the actual stored path/extension on lookup (see cached_path()).
    std::filesystem::path final_path_for(const std::string& sha256) const;
    std::filesystem::path artwork_path_for(const std::string& sha256,
                                           const std::string& ext = ".jpg") const;
    // On-disk staging path for a download-in-progress.
    std::filesystem::path temp_path_for(const std::string& token) const;
private:
    std::filesystem::path root_;
    sqlite3* db_ = nullptr;
    mutable std::mutex mutex_;
    std::atomic<uint64_t> limit_{2ULL * 1024 * 1024 * 1024};
    // Separate artwork budget so audio can never starve artwork (and vice
    // versa). Default 256 MB for artwork.
    std::atomic<uint64_t> artwork_limit_{256ULL * 1024 * 1024};
    std::atomic<int64_t> ttl_seconds_{604800};  // 7 days provisional (spec 7.8)
    bool exec_sql(const char* sql);
    void touch_locked(const std::string& sha256);
    uint64_t usage_locked() const;
    uint64_t usage_locked(Kind kind) const;
    // Migrate an existing cache DB to add TTL columns if missing.
    bool migrate_ttl_columns_locked();
    // Migrate an existing cache DB to add the kind column if missing.
    bool migrate_kind_column_locked();
    // Per-kind LRU eviction used by evict().
    void evict_kind_locked(Kind kind, EvictResult& result);
    EvictResult evict_expired_locked();
};
}  // namespace lollypop
