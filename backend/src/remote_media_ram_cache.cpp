/**
 * Lollypop C++ - Remote Media RAM Stream Cache Implementation (spec 7)
 */

#include "remote/remote_media_ram_cache.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <limits>
#include <sstream>

namespace lollypop {

RemoteMediaRamCache::RemoteMediaRamCache(uint64_t limit_bytes,
                                         size_t chunk_size)
    : limit_bytes_(limit_bytes), chunk_size_(chunk_size) {}

RemoteMediaRamCache::~RemoteMediaRamCache() = default;

uint64_t RemoteMediaRamCache::now_ms() const {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now().time_since_epoch())
            .count());
}

void RemoteMediaRamCache::move_to_front_locked(const std::string& key) {
    auto lit = lru_index_.find(key);
    if (lit != lru_index_.end()) {
        lru_order_.splice(lru_order_.begin(), lru_order_, lit->second);
        lit->second = lru_order_.begin();
    } else {
        lru_order_.push_front(key);
        lru_index_[key] = lru_order_.begin();
    }
}

size_t RemoteMediaRamCache::priority_rank_locked(const std::string& content_id) const {
    if (!window_active_) return 0;
    auto it = window_rank_.find(content_id);
    return it == window_rank_.end() ? std::numeric_limits<size_t>::max()
                                    : it->second;
}

std::optional<CacheChunk> RemoteMediaRamCache::get(
    const std::string& content_id, size_t chunk_index) {
    std::string key = content_id + "|" + std::to_string(chunk_index);

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = chunks_.find(key);
    if (it == chunks_.end()) {
        misses_.fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
    }

    // O(1) LRU update: move to front (MRU)
    auto& entry = it->second;
    entry.access_ms = now_ms();
    move_to_front_locked(key);

    hits_.fetch_add(1, std::memory_order_relaxed);
    return entry.chunk;
}

bool RemoteMediaRamCache::put(const std::string& content_id,
                              size_t chunk_index,
                              std::vector<uint8_t> data) {
    if (data.empty()) return false;

    uint64_t chunk_bytes = static_cast<uint64_t>(data.size());
    // Per-chunk metadata overhead counts toward the budget (spec 7.1).
    uint64_t total_needed = chunk_bytes + kMetadataOverheadPerChunk;

    if (total_needed > limit_bytes_) {
        // A single chunk (including metadata) that cannot fit the budget is
        // never stored; streaming continues uncached.
        std::cerr << "RemoteMediaRamCache: chunk (" << chunk_bytes
                  << " bytes) exceeds cache limit (" << limit_bytes_
                  << " bytes); streaming uncached." << std::endl;
        return false;
    }

    std::string key = content_id + "|" + std::to_string(chunk_index);

    std::lock_guard<std::mutex> lock(mutex_);
    // Never retain chunks for songs outside the active playback window.
    if (window_active_ && window_rank_.count(content_id) == 0) return false;

    // Replace if already present. Move to MRU before eviction so the entry we
    // are updating cannot become the eviction victim.
    auto existing = chunks_.find(key);
    if (existing != chunks_.end()) {
        uint64_t old_bytes = existing->second.chunk.size_bytes;
        existing->second.chunk.data = std::move(data);
        existing->second.chunk.size_bytes = chunk_bytes;
        existing->second.chunk.content_id = content_id;
        existing->second.chunk.chunk_index = chunk_index;
        existing->second.access_ms = now_ms();
        int64_t delta = static_cast<int64_t>(chunk_bytes) -
                        static_cast<int64_t>(old_bytes);
        if (delta > 0) {
            bytes_used_.fetch_add(delta, std::memory_order_relaxed);
        } else if (delta < 0) {
            bytes_used_.fetch_sub(static_cast<uint64_t>(-delta),
                                  std::memory_order_relaxed);
        }
        move_to_front_locked(key);
        // Budget already accounts for the new size; evict only if needed.
        evict_to_fit(0);
        return true;
    }

    // Ensure room: evict LRU chunks (lowest priority first) until we fit.
    evict_to_fit(total_needed);

    ChunkEntry entry;
    entry.chunk.content_id = content_id;
    entry.chunk.chunk_index = chunk_index;
    entry.chunk.data = std::move(data);
    entry.chunk.size_bytes = chunk_bytes;
    entry.access_ms = now_ms();

    chunks_.emplace(key, std::move(entry));
    lru_order_.push_front(key);
    lru_index_[key] = lru_order_.begin();
    bytes_used_.fetch_add(total_needed, std::memory_order_relaxed);

    return true;
}

void RemoteMediaRamCache::evict_to_fit(uint64_t needed_bytes) {
    // Evict from lowest priority (LRU within that priority) until we fit.
    while (bytes_used_.load() + needed_bytes > limit_bytes_ &&
           !chunks_.empty()) {
        evict_lru_locked();
    }
}

void RemoteMediaRamCache::evict_lru_locked() {
    // Walk from LRU (back) to MRU (front) and select the chunk with the
    // lowest priority (largest rank). Ties break toward the LRU end.
    std::string victim_key;
    size_t worst_rank = 0;
    bool found = false;
    for (auto it = lru_order_.rbegin(); it != lru_order_.rend(); ++it) {
        auto cit = chunks_.find(*it);
        if (cit == chunks_.end()) {
            continue;  // stale LRU entry, cleaned up below
        }
        size_t rank = priority_rank_locked(cit->second.chunk.content_id);
        if (!found || rank > worst_rank) {
            victim_key = *it;
            worst_rank = rank;
            found = true;
        }
        // Highest possible rank: cannot get worse than this.
        if (rank == std::numeric_limits<size_t>::max()) break;
    }
    if (!found) {
        // No live chunks left; resynchronize accounting.
        bytes_used_.store(0, std::memory_order_relaxed);
        lru_order_.clear();
        lru_index_.clear();
        return;
    }

    auto vit = chunks_.find(victim_key);
    if (vit == chunks_.end()) return;  // defensive

    uint64_t freed = vit->second.chunk.size_bytes +
                     kMetadataOverheadPerChunk;
    chunks_.erase(vit);
    auto lit = lru_index_.find(victim_key);
    if (lit != lru_index_.end()) {
        lru_order_.erase(lit->second);
        lru_index_.erase(lit);
    }
    uint64_t used = bytes_used_.load(std::memory_order_relaxed);
    bytes_used_.store(used > freed ? used - freed : 0,
                      std::memory_order_relaxed);
    evictions_.fetch_add(1, std::memory_order_relaxed);
    evicted_bytes_.fetch_add(freed, std::memory_order_relaxed);
}

void RemoteMediaRamCache::evict_content(const std::string& content_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> to_remove;
    for (auto& kv : chunks_) {
        if (kv.second.chunk.content_id == content_id) {
            to_remove.push_back(kv.first);
        }
    }
    for (const auto& key : to_remove) {
        auto vit = chunks_.find(key);
        if (vit == chunks_.end()) continue;
        uint64_t freed = vit->second.chunk.size_bytes +
                         kMetadataOverheadPerChunk;
        chunks_.erase(vit);
        auto lit = lru_index_.find(key);
        if (lit != lru_index_.end()) {
            lru_order_.erase(lit->second);
            lru_index_.erase(lit);
        }
        uint64_t used = bytes_used_.load(std::memory_order_relaxed);
        bytes_used_.store(used > freed ? used - freed : 0,
                          std::memory_order_relaxed);
        evictions_.fetch_add(1, std::memory_order_relaxed);
        evicted_bytes_.fetch_add(freed, std::memory_order_relaxed);
    }
}

void RemoteMediaRamCache::set_priority_window(
    std::vector<std::string> ordered_content_ids) {
    std::lock_guard<std::mutex> lock(mutex_);
    window_rank_.clear();
    window_active_ = !ordered_content_ids.empty();
    for (size_t i = 0; i < ordered_content_ids.size(); ++i) {
        window_rank_.emplace(ordered_content_ids[i], i);
    }

    // Immediately drop chunks for content outside the new window (including
    // the song that just finished playing).
    std::vector<std::string> to_remove;
    for (const auto& [key, entry] : chunks_) {
        if (window_rank_.count(entry.chunk.content_id) == 0) {
            to_remove.push_back(key);
        }
    }
    for (const auto& key : to_remove) {
        auto vit = chunks_.find(key);
        if (vit == chunks_.end()) continue;
        uint64_t freed = vit->second.chunk.size_bytes +
                         kMetadataOverheadPerChunk;
        chunks_.erase(vit);
        auto lit = lru_index_.find(key);
        if (lit != lru_index_.end()) {
            lru_order_.erase(lit->second);
            lru_index_.erase(lit);
        }
        uint64_t used = bytes_used_.load(std::memory_order_relaxed);
        bytes_used_.store(used > freed ? used - freed : 0,
                          std::memory_order_relaxed);
        evictions_.fetch_add(1, std::memory_order_relaxed);
        evicted_bytes_.fetch_add(freed, std::memory_order_relaxed);
    }
    evict_to_fit(0);
}

size_t RemoteMediaRamCache::chunk_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return chunks_.size();
}

RamCacheStats RemoteMediaRamCache::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    RamCacheStats s;
    s.bytes_used = bytes_used_.load(std::memory_order_relaxed);
    s.bytes_limit = limit_bytes_;
    s.chunks_cached = chunks_.size();
    s.hits = hits_.load(std::memory_order_relaxed);
    s.misses = misses_.load(std::memory_order_relaxed);
    s.evictions = evictions_.load(std::memory_order_relaxed);
    s.evicted_bytes = evicted_bytes_.load(std::memory_order_relaxed);
    return s;
}

} // namespace lollypop
