/**
 * Lollypop C++ - Cached Cloud Source (spec 8)
 *
 * Read-through source for remote FLAC streaming: resolves byte-range reads
 * from RAM cache -> disk cache -> HTTP range fetch. Used by the audio
 * engine's appsrc pipeline when MediaTransport::CachedStream is selected.
 *
 * Chunks are fetched on demand and promoted into the RAM cache. The
 * PrefetchScheduler (spec 7.5) proactively warms the cache for upcoming
 * tracks so reads are typically served from RAM.
 *
 * Thread-safe.
 */

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace lollypop {

class RemoteMediaRamCache;
class RemoteMediaCache;
class RemoteMediaTransport;
struct CancellationToken;

// Result of a range read: number of bytes actually read.
struct ReadResult {
    uint64_t bytes_read = 0;
    bool eof = false;
};

// A single cached chunk's location hint.
enum class ChunkSource { Ram, Disk, Cloud, Missing };

class CachedCloudSource {
public:
    // content_id: sha256 or remote object identity.
    // stream_url: signed URL for cloud range fetches (from resolver).
    // total_size: total compressed size of the object in bytes.
    // chunk_size: must match RemoteMediaRamCache::kDefaultChunkSize (256 KiB).
    CachedCloudSource(std::string content_id, std::string stream_url,
                      uint64_t total_size, size_t chunk_size,
                      RemoteMediaRamCache* ram_cache,
                      RemoteMediaCache* disk_cache,
                      RemoteMediaTransport* transport,
                      bool start_prefetch_worker = true);

    ~CachedCloudSource();

    CachedCloudSource(const CachedCloudSource&) = delete;
    CachedCloudSource& operator=(const CachedCloudSource&) = delete;

    // Read up to `length` bytes starting at `offset` into `buffer`.
    // Returns bytes actually read and whether EOF was reached.
    // Missing chunks are fetched from disk cache or HTTP range (blocking).
    ReadResult read_at(uint64_t offset, uint64_t length,
                       std::vector<uint8_t>& buffer);

    uint64_t total_size() const { return total_size_; }
    size_t chunk_size() const { return chunk_size_; }
    const std::string& content_id() const { return content_id_; }
    const std::string& stream_url() const { return stream_url_; }

    // Where a given byte offset would be served from (without fetching).
    ChunkSource source_at(uint64_t offset) const;

    // Trigger best-effort prefetch of next N chunks from current read position.
    // Non-blocking; safe to call from streaming thread. Uses single-flight
    // protection to avoid duplicate downloads.
    void prefetch_next_chunks(uint64_t current_offset, int num_chunks = 4);

private:
    struct PrefetchState {
        std::mutex mutex;
        std::condition_variable cv;
        std::unordered_set<size_t> in_flight;      // chunk indices being fetched
        std::unordered_set<size_t> completed;      // chunk indices already cached
        bool stop = false;
        std::thread worker;
    };

    uint64_t chunk_index_for(uint64_t offset) const;
    uint64_t chunk_offset_for(uint64_t chunk_index) const;
    uint64_t chunk_start_byte(size_t chunk_index) const;
    uint64_t chunk_end_byte(size_t chunk_index) const;
    bool read_chunk_from_ram(size_t chunk_index,
                             std::vector<uint8_t>& out);
    bool read_chunk_from_disk(size_t chunk_index,
                              std::vector<uint8_t>& out);
    bool fetch_chunk_from_cloud(size_t chunk_index,
                                std::vector<uint8_t>& out,
                                const CancellationToken& cancel,
                                bool& eof);
    bool store_chunk_in_ram(size_t chunk_index,
                            const std::vector<uint8_t>& data);

    void prefetch_loop();
    bool try_acquire_chunk(size_t chunk_index);
    void release_chunk(size_t chunk_index);

    std::string content_id_;
    std::string stream_url_;
    uint64_t total_size_;
    size_t chunk_size_;

    RemoteMediaRamCache* ram_cache_ = nullptr;
    RemoteMediaCache* disk_cache_ = nullptr;
    RemoteMediaTransport* transport_ = nullptr;

    std::unique_ptr<PrefetchState> prefetch_;
};

} // namespace lollypop
