/**
 * Lollypop C++ - Cached Cloud Source Implementation (spec 8)
 */

#include "remote/cached_cloud_source.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <algorithm>

#include "remote/cancellation.hpp"
#include "remote/remote_media_cache.hpp"
#include "remote/remote_media_ram_cache.hpp"
#include "remote/remote_media_transport.hpp"

namespace lollypop {

CachedCloudSource::CachedCloudSource(std::string content_id,
                                     std::string stream_url,
                                     uint64_t total_size, size_t chunk_size,
                                     RemoteMediaRamCache* ram_cache,
                                     RemoteMediaCache* disk_cache,
                                     RemoteMediaTransport* transport,
                                     bool start_prefetch_worker)
    : content_id_(std::move(content_id)),
      stream_url_(std::move(stream_url)),
      total_size_(total_size),
      chunk_size_(chunk_size),
      ram_cache_(ram_cache),
      disk_cache_(disk_cache),
      transport_(transport),
      prefetch_(std::make_unique<PrefetchState>()) {
    if (start_prefetch_worker) {
        prefetch_->worker = std::thread(&CachedCloudSource::prefetch_loop, this);
    }
}

CachedCloudSource::~CachedCloudSource() {
    if (prefetch_) {
        {
            std::lock_guard<std::mutex> lock(prefetch_->mutex);
            prefetch_->stop = true;
        }
        prefetch_->cv.notify_one();
        if (prefetch_->worker.joinable()) {
            prefetch_->worker.join();
        }
    }
}

uint64_t CachedCloudSource::chunk_index_for(uint64_t offset) const {
    if (chunk_size_ == 0) return 0;
    return static_cast<size_t>(offset / chunk_size_);
}

uint64_t CachedCloudSource::chunk_offset_for(uint64_t chunk_index) const {
    return static_cast<uint64_t>(chunk_index) * chunk_size_;
}

uint64_t CachedCloudSource::chunk_start_byte(size_t chunk_index) const {
    return chunk_offset_for(chunk_index);
}

uint64_t CachedCloudSource::chunk_end_byte(size_t chunk_index) const {
    uint64_t start = chunk_start_byte(chunk_index);
    uint64_t end = start + chunk_size_ - 1;
    // total_size_ == 0 means unknown length (stream until EOF).
    if (total_size_ > 0 && end >= total_size_) end = total_size_ - 1;
    return end;
}

bool CachedCloudSource::read_chunk_from_ram(size_t chunk_index,
                                            std::vector<uint8_t>& out) {
    if (!ram_cache_) return false;
    auto chunk = ram_cache_->get(content_id_, chunk_index);
    if (!chunk) return false;
    out = std::move(chunk->data);
    return true;
}

bool CachedCloudSource::read_chunk_from_disk(size_t chunk_index,
                                             std::vector<uint8_t>& out) {
    if (!disk_cache_) return false;
    if (!disk_cache_->is_cached(content_id_)) return false;

    auto path_opt = disk_cache_->cached_path(content_id_);
    if (!path_opt.has_value() || path_opt->empty()) return false;

    uint64_t start = chunk_start_byte(chunk_index);
    uint64_t end = chunk_end_byte(chunk_index);
    uint64_t len = end - start + 1;

    std::ifstream file(*path_opt, std::ios::binary);
    if (!file) return false;
    file.seekg(static_cast<std::streamoff>(start));
    if (!file) return false;

    // For unknown total size, clamp to actual file size.
    if (total_size_ == 0) {
        file.seekg(0, std::ios::end);
        std::streamoff file_size = file.tellg();
        if (file_size < 0 || static_cast<uint64_t>(file_size) <= start) return false;
        uint64_t available = static_cast<uint64_t>(file_size) - start;
        if (len > available) len = available;
        file.seekg(static_cast<std::streamoff>(start));
    }

    out.resize(static_cast<size_t>(len));
    file.read(reinterpret_cast<char*>(out.data()),
              static_cast<std::streamsize>(len));
    const auto got = static_cast<size_t>(file.gcount());
    if (got == 0) return false;
    out.resize(got);
    // For known size require full chunk; for unknown size accept partial (EOF).
    if (total_size_ > 0) return got == static_cast<size_t>(len);
    return true;
}

bool CachedCloudSource::fetch_chunk_from_cloud(size_t chunk_index,
                                               std::vector<uint8_t>& out,
                                               const CancellationToken& cancel,
                                               bool& eof) {
    eof = false;
    if (!transport_ || stream_url_.empty()) return false;
    if (cancel.cancelled()) return false;

    uint64_t start = chunk_start_byte(chunk_index);
    uint64_t end = chunk_end_byte(chunk_index);

    auto res = transport_->download_range(stream_url_, std::nullopt, start, end,
                                          cancel);
    if (!res) {
        // A 416 means the requested range starts at/after the object's end.
        // For an unknown-length object this is a clean EOF signal.
        if (res.error.http_status == 416) {
            eof = true;
            return false;
        }
        std::cerr << "CachedCloudSource: cloud fetch failed for chunk "
                  << chunk_index << ": " << res.error.message << std::endl;
        return false;
    }
    out = std::move(res.value.value());
    return true;
}

bool CachedCloudSource::store_chunk_in_ram(size_t chunk_index,
                                           const std::vector<uint8_t>& data) {
    if (!ram_cache_) return false;
    return ram_cache_->put(content_id_, chunk_index,
                           std::vector<uint8_t>(data));
}

ChunkSource CachedCloudSource::source_at(
    uint64_t offset) const {
    if (total_size_ > 0 && offset >= total_size_) return ChunkSource::Missing;
    size_t chunk_index = chunk_index_for(offset);
    if (ram_cache_ && ram_cache_->get(content_id_, chunk_index).has_value())
        return ChunkSource::Ram;
    // Disk cache is a whole-file cache; only report Disk when the full object
    // is known-cached (range reads are served from that file).
    if (disk_cache_ && disk_cache_->is_cached(content_id_))
        return ChunkSource::Disk;
    return ChunkSource::Cloud;
}

ReadResult CachedCloudSource::read_at(
    uint64_t offset, uint64_t length, std::vector<uint8_t>& buffer) {
    ReadResult result;
    if (total_size_ > 0 && offset >= total_size_) {
        result.eof = true;
        return result;
    }
    const uint64_t remaining =
        (total_size_ > 0) ? (total_size_ - offset) : length;
    uint64_t to_read = std::min(length, remaining);
    buffer.clear();
    buffer.reserve(static_cast<size_t>(to_read));

    CancellationToken cancel;  // blocking read; cancellation checked per fetch

    uint64_t read_so_far = 0;
    while (read_so_far < to_read) {
        uint64_t cur_offset = offset + read_so_far;
        size_t chunk_index = chunk_index_for(cur_offset);
        uint64_t chunk_start = chunk_start_byte(chunk_index);
        uint64_t chunk_end = chunk_end_byte(chunk_index);

        // Bytes available in this chunk from cur_offset.
        uint64_t chunk_avail = chunk_end - cur_offset + 1;
        uint64_t need = to_read - read_so_far;
        uint64_t take = std::min(chunk_avail, need);

        // Try RAM first.
        std::vector<uint8_t> chunk_data;
        bool got_chunk = read_chunk_from_ram(chunk_index, chunk_data);
        if (!got_chunk) {
            // Try disk cache (full-file cache only).
            if (read_chunk_from_disk(chunk_index, chunk_data)) {
                store_chunk_in_ram(chunk_index, chunk_data); // promote to RAM
                got_chunk = true;
            }
        }
        if (!got_chunk) {
            // Fetch from cloud.
            bool fetch_eof = false;
            if (fetch_chunk_from_cloud(chunk_index, chunk_data, cancel,
                                       fetch_eof)) {
                store_chunk_in_ram(chunk_index, chunk_data);
                got_chunk = true;
            } else if (fetch_eof) {
                result.bytes_read = read_so_far;
                result.eof = true;
                return result;
            }
        }
        if (!got_chunk) {
            // All sources failed: stop here.
            break;
        }

        size_t within_chunk =
            static_cast<size_t>(cur_offset - chunk_start);
        if (within_chunk >= chunk_data.size()) break;
        size_t available = chunk_data.size() - within_chunk;
        size_t n = static_cast<size_t>(std::min<uint64_t>(take, available));
        if (n == 0) break;
        buffer.insert(buffer.end(),
                      chunk_data.begin() + static_cast<std::ptrdiff_t>(within_chunk),
                      chunk_data.begin() + static_cast<std::ptrdiff_t>(within_chunk + n));
        read_so_far += n;
        // Short read means EOF (unknown total size) or truncated source.
        if (n < take) {
            result.bytes_read = read_so_far;
            result.eof = true;
            return result;
        }
    }

    result.bytes_read = read_so_far;
    if (total_size_ > 0) {
        result.eof = (offset + read_so_far >= total_size_);
    } else {
        // Unknown size: EOF when we could not satisfy the requested read.
        result.eof = (read_so_far < to_read);
    }
    return result;
}

void CachedCloudSource::prefetch_next_chunks(uint64_t current_offset, int num_chunks) {
    if (!prefetch_ || !transport_ || stream_url_.empty()) return;
    size_t start_index = chunk_index_for(current_offset);
    {
        std::lock_guard<std::mutex> lock(prefetch_->mutex);
        // Mark upcoming chunks as interesting (will be fetched if not already cached)
        for (int i = 1; i <= num_chunks; ++i) {
            size_t idx = start_index + i;
            // Skip if already completed or in flight
            if (prefetch_->completed.count(idx) || prefetch_->in_flight.count(idx)) continue;
            // Check if already in RAM or disk cache
            if (ram_cache_ && ram_cache_->get(content_id_, idx).has_value()) {
                prefetch_->completed.insert(idx);
                continue;
            }
            if (disk_cache_ && disk_cache_->is_cached(content_id_)) {
                prefetch_->completed.insert(idx);
                continue;
            }
        }
    }
    prefetch_->cv.notify_one();
}

bool CachedCloudSource::try_acquire_chunk(size_t chunk_index) {
    std::lock_guard<std::mutex> lock(prefetch_->mutex);
    if (prefetch_->in_flight.count(chunk_index) || prefetch_->completed.count(chunk_index)) {
        return false;
    }
    prefetch_->in_flight.insert(chunk_index);
    return true;
}

void CachedCloudSource::release_chunk(size_t chunk_index) {
    std::lock_guard<std::mutex> lock(prefetch_->mutex);
    prefetch_->in_flight.erase(chunk_index);
    prefetch_->completed.insert(chunk_index);
    prefetch_->cv.notify_one();
}

void CachedCloudSource::prefetch_loop() {
    CancellationToken cancel;  // lifetime tied to this source
    while (true) {
        std::vector<size_t> to_fetch;
        {
            std::unique_lock<std::mutex> lock(prefetch_->mutex);
            if (prefetch_->stop) break;
            // Collect chunks that are in_flight but not yet completed
            // (we only fetch what was marked via prefetch_next_chunks)
            for (size_t idx : prefetch_->in_flight) {
                if (!prefetch_->completed.count(idx)) {
                    to_fetch.push_back(idx);
                }
            }
            if (to_fetch.empty()) {
                prefetch_->cv.wait_for(lock, std::chrono::milliseconds(200),
                                       [this] { return prefetch_->stop; });
                if (prefetch_->stop) break;
                continue;
            }
        }

        // Fetch chunks outside the lock
        for (size_t idx : to_fetch) {
            if (cancel.cancelled()) break;

            std::vector<uint8_t> chunk_data;
            bool eof = false;
            if (fetch_chunk_from_cloud(idx, chunk_data, cancel, eof)) {
                store_chunk_in_ram(idx, chunk_data);
                release_chunk(idx);
            } else if (eof) {
                // Mark as completed so we don't retry
                release_chunk(idx);
                break;
            } else {
                // On error, release so it can be retried later
                std::lock_guard<std::mutex> lock(prefetch_->mutex);
                prefetch_->in_flight.erase(idx);
            }
        }
    }
}

} // namespace lollypop
