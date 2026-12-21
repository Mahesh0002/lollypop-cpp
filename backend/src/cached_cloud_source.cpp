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
                                     RemoteMediaTransport* transport)
    : content_id_(std::move(content_id)),
      stream_url_(std::move(stream_url)),
      total_size_(total_size),
      chunk_size_(chunk_size),
      ram_cache_(ram_cache),
      disk_cache_(disk_cache),
      transport_(transport) {}

CachedCloudSource::~CachedCloudSource() = default;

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
    if (end >= total_size_) end = total_size_ - 1;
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

    out.resize(static_cast<size_t>(len));
    file.read(reinterpret_cast<char*>(out.data()),
              static_cast<std::streamsize>(len));
    return static_cast<size_t>(file.gcount()) == out.size();
}

bool CachedCloudSource::fetch_chunk_from_cloud(size_t chunk_index,
                                               std::vector<uint8_t>& out,
                                               const CancellationToken& cancel) {
    if (!transport_ || stream_url_.empty()) return false;
    if (cancel.cancelled()) return false;

    uint64_t start = chunk_start_byte(chunk_index);
    uint64_t end = chunk_end_byte(chunk_index);

    auto res = transport_->download_range(stream_url_, std::nullopt, start, end,
                                          cancel);
    if (!res) {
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
    if (offset >= total_size_) return ChunkSource::Missing;
    size_t chunk_index = chunk_index_for(offset);
    if (ram_cache_ && ram_cache_->get(content_id_, chunk_index).has_value())
        return ChunkSource::Ram;
    if (disk_cache_ && disk_cache_->is_cached(content_id_))
        return ChunkSource::Disk;
    return ChunkSource::Cloud;
}

ReadResult CachedCloudSource::read_at(
    uint64_t offset, uint64_t length, std::vector<uint8_t>& buffer) {
    ReadResult result;
    if (offset >= total_size_) {
        result.eof = true;
        return result;
    }
    uint64_t remaining = total_size_ - offset;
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
        if (read_chunk_from_ram(chunk_index, chunk_data)) {
            // chunk_data covers [chunk_start, chunk_end]; we need
            // [cur_offset, cur_offset + take).
            size_t within_chunk =
                static_cast<size_t>(cur_offset - chunk_start);
            buffer.insert(buffer.end(),
                          chunk_data.begin() + within_chunk,
                          chunk_data.begin() + within_chunk + take);
            read_so_far += take;
            continue;
        }

        // Try disk cache.
        if (read_chunk_from_disk(chunk_index, chunk_data)) {
            store_chunk_in_ram(chunk_index, chunk_data); // promote to RAM
            size_t within_chunk =
                static_cast<size_t>(cur_offset - chunk_start);
            buffer.insert(buffer.end(),
                          chunk_data.begin() + within_chunk,
                          chunk_data.begin() + within_chunk + take);
            read_so_far += take;
            continue;
        }

        // Fetch from cloud.
        if (fetch_chunk_from_cloud(chunk_index, chunk_data, cancel)) {
            store_chunk_in_ram(chunk_index, chunk_data);
            size_t within_chunk =
                static_cast<size_t>(cur_offset - chunk_start);
            buffer.insert(buffer.end(),
                          chunk_data.begin() + within_chunk,
                          chunk_data.begin() + within_chunk + take);
            read_so_far += take;
            continue;
        }

        // All sources failed: stop here.
        break;
    }

    result.bytes_read = read_so_far;
    result.eof = (read_so_far == to_read && offset + to_read >= total_size_);
    return result;
}

} // namespace lollypop
