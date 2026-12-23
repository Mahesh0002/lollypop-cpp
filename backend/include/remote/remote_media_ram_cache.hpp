/**
 * Lollypop C++ - Remote Media RAM Stream Cache (spec 7)
 *
 * Bounded compressed-audio streaming cache with a hard 200 MiB cap
 * (209,715,200 bytes). Stores fixed-size chunks keyed by
 * (content_id, chunk_index). This is the working set for active and
 * prefetched remote tracks; it is separate from the whole-file disk cache
 * (RemoteMediaCache) and from artwork/decoded-audio memory.
 *
 * Accounting boundary: only the managed compressed chunk bytes plus a small
 * fixed per-chunk metadata overhead count toward the 200 MiB budget. GTK,
 * GStreamer buffers, decoded PCM, artwork, and the disk cache are explicitly
 * excluded (see spec 7.1).
 *
 * Thread-safe: all public methods are safe to call from any thread.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace lollypop {

// A single compressed chunk of a remote track.
struct CacheChunk {
    std::string content_id;   // sha256 or remote object id
    size_t chunk_index = 0;   // 0-based chunk number
    std::vector<uint8_t> data; // compressed bytes (FLAC frame data)
    uint64_t size_bytes = 0;  // data.size()
    uint64_t last_access_ms = 0; // for LRU
};

// Statistics exposed for diagnostics/observability.
struct RamCacheStats {
    uint64_t bytes_used = 0;
    uint64_t bytes_limit = 0;
    size_t chunks_cached = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t evictions = 0;
    uint64_t evicted_bytes = 0;
};

class RemoteMediaRamCache {
public:
    // Default cap: 192 MiB. Sized for the 3-song streaming window
    // (current > next > next-next) while keeping RAM strictly bounded.
    static constexpr uint64_t kDefaultLimitBytes = 192ULL * 1024 * 1024;

    // Fixed chunk size (spec 7.x): 256 KiB chunks. Tunable constant.
    static constexpr size_t kDefaultChunkSize = 256 * 1024;

    explicit RemoteMediaRamCache(uint64_t limit_bytes = kDefaultLimitBytes,
                                 size_t chunk_size = kDefaultChunkSize);
    ~RemoteMediaRamCache();

    RemoteMediaRamCache(const RemoteMediaRamCache&) = delete;
    RemoteMediaRamCache& operator=(const RemoteMediaRamCache&) = delete;

    // Per-chunk metadata overhead counted toward the 200 MiB budget
    // (spec 7.1).
    static constexpr size_t kMetadataOverheadPerChunk = 64;

    // Returns the chunk if present (and updates LRU timestamp), else nullopt.
    std::optional<CacheChunk> get(const std::string& content_id,
                                  size_t chunk_index);

    // Stores a chunk. Returns false (and does not store) if the chunk alone
    // exceeds the remaining budget after eviction of all evictable chunks.
    bool put(const std::string& content_id, size_t chunk_index,
             std::vector<uint8_t> data);

    // Removes all chunks for a content id (e.g. when a track ends or is skipped).
    void evict_content(const std::string& content_id);

    // Restrict the cache to an ordered priority window of content ids.
    // The first entry has the highest priority (current track), the last the
    // lowest (next-next). Chunks for content ids outside the window are
    // evicted immediately. An empty window clears the restriction and evicts
    // everything currently cached.
    void set_priority_window(std::vector<std::string> ordered_content_ids);

    // Total bytes currently held (compressed data + overhead).
    uint64_t bytes_used() const { return bytes_used_.load(); }

    uint64_t limit_bytes() const { return limit_bytes_; }

    size_t chunk_count() const;

    RamCacheStats stats() const;

    // Monotonic clock in ms for LRU tracking; tests may inject.
    using Clock = std::chrono::steady_clock;

private:
    struct ChunkEntry {
        CacheChunk chunk;
        uint64_t access_ms = 0;
    };

    void evict_to_fit(uint64_t needed_bytes);
    void evict_lru_locked();
    uint64_t now_ms() const;
    // Lower rank = higher priority. No window set => unbounded priority.
    size_t priority_rank_locked(const std::string& content_id) const;
    void move_to_front_locked(const std::string& key);

    mutable std::mutex mutex_;
    uint64_t limit_bytes_;
    size_t chunk_size_;
    std::atomic<uint64_t> bytes_used_{0};

    // Priority-ordered window (current > next > next-next).
    bool window_active_ = false;
    std::unordered_map<std::string, size_t> window_rank_;

    // Key: content_id + "|" + chunk_index
    std::unordered_map<std::string, ChunkEntry> chunks_;
    // LRU list: front = MRU, back = LRU. O(1) move-to-front via splice.
    std::list<std::string> lru_order_;
    // Map from key to iterator in lru_order_ for O(1) updates.
    std::unordered_map<std::string, std::list<std::string>::iterator> lru_index_;

    // Counters (monotonic, no reset).
    std::atomic<uint64_t> hits_{0};
    std::atomic<uint64_t> misses_{0};
    std::atomic<uint64_t> evictions_{0};
    std::atomic<uint64_t> evicted_bytes_{0};
};

} // namespace lollypop
