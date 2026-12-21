/**
 * Lollypop C++ - Remote Media RAM Stream Cache Implementation (spec 7)
 */

#include "remote/remote_media_ram_cache.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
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

std::optional<CacheChunk> RemoteMediaRamCache::get(
    const std::string& content_id, size_t chunk_index) {
    std::string key = content_id + "|" + std::to_string(chunk_index);

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = chunks_.find(key);
    if (it == chunks_.end()) {
        misses_.fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
    }

    // Refresh LRU: move to back of lru_order_.
    auto& entry = it->second;
    entry.access_ms = now_ms();

    auto pos_it = lru_index_.find(key);
    if (pos_it != lru_index_.end()) {
        size_t pos = pos_it->second;
        std::string moved = std::move(lru_order_[pos]);
        lru_order_.erase(lru_order_.begin() +
                         static_cast<std::ptrdiff_t>(pos));
        // Rebuild indices after erase (O(n), acceptable for bounded cache).
        lru_index_.clear();
        for (size_t i = 0; i < lru_order_.size(); ++i)
            lru_index_[lru_order_[i]] = i;
        lru_order_.push_back(std::move(moved));
        lru_index_[lru_order_.back()] = lru_order_.size() - 1;
    }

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

    if (chunk_bytes > limit_bytes_) {
        // A single chunk larger than the entire budget cannot be cached.
        std::cerr << "RemoteMediaRamCache: chunk (" << chunk_bytes
                  << " bytes) exceeds cache limit (" << limit_bytes_
                  << " bytes); streaming uncached." << std::endl;
        return false;
    }

    std::string key = content_id + "|" + std::to_string(chunk_index);

    std::lock_guard<std::mutex> lock(mutex_);

    // Replace if already present.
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
            evict_to_fit(bytes_used_.load());
        }
        return true;
    }

    // Ensure room: evict LRU chunks until we fit.
    evict_to_fit(total_needed);

    ChunkEntry entry;
    entry.chunk.content_id = content_id;
    entry.chunk.chunk_index = chunk_index;
    entry.chunk.data = std::move(data);
    entry.chunk.size_bytes = chunk_bytes;
    entry.access_ms = now_ms();

    chunks_.emplace(key, std::move(entry));
    lru_order_.push_back(key);
    lru_index_[key] = lru_order_.size() - 1;
    bytes_used_.fetch_add(total_needed, std::memory_order_relaxed);

    return true;
}

void RemoteMediaRamCache::evict_to_fit(uint64_t needed_bytes) {
    // Evict from LRU front until needed_bytes fits within the limit.
    while (bytes_used_.load() + needed_bytes > limit_bytes_ &&
           !chunks_.empty()) {
        // LRU front = least recently used.
        const std::string& victim_key = lru_order_.front();
        auto vit = chunks_.find(victim_key);
        if (vit == chunks_.end()) {
            // Should not happen; defensive.
            lru_order_.erase(lru_order_.begin());
            lru_index_.clear();
            for (size_t i = 0; i < lru_order_.size(); ++i)
                lru_index_[lru_order_[i]] = i;
            continue;
        }
        uint64_t freed = vit->second.chunk.size_bytes +
                         kMetadataOverheadPerChunk;
        chunks_.erase(vit);
        lru_order_.erase(lru_order_.begin());
        lru_index_.clear();
        for (size_t i = 0; i < lru_order_.size(); ++i)
            lru_index_[lru_order_[i]] = i;
        bytes_used_.fetch_sub(freed, std::memory_order_relaxed);
        evictions_.fetch_add(1, std::memory_order_relaxed);
        evicted_bytes_.fetch_add(freed, std::memory_order_relaxed);
    }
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
        auto pit = lru_index_.find(key);
        if (pit != lru_index_.end()) {
            size_t pos = pit->second;
            lru_order_.erase(lru_order_.begin() +
                             static_cast<std::ptrdiff_t>(pos));
        }
        lru_index_.clear();
        for (size_t i = 0; i < lru_order_.size(); ++i)
            lru_index_[lru_order_[i]] = i;
        bytes_used_.fetch_sub(freed, std::memory_order_relaxed);
        evictions_.fetch_add(1, std::memory_order_relaxed);
        evicted_bytes_.fetch_add(freed, std::memory_order_relaxed);
    }
}

size_t RemoteMediaRamCache::chunk_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return chunks_.size();
}

RamCacheStats RemoteMediaRamCache::stats() const {
    RamCacheStats s;
    s.bytes_used = bytes_used_.load(std::memory_order_relaxed);
    s.bytes_limit = limit_bytes_;
    s.chunks_cached = chunk_count();
    s.hits = hits_.load(std::memory_order_relaxed);
    s.misses = misses_.load(std::memory_order_relaxed);
    s.evictions = evictions_.load(std::memory_order_relaxed);
    s.evicted_bytes = evicted_bytes_.load(std::memory_order_relaxed);
    return s;
}

} // namespace lollypop
