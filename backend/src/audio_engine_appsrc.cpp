#include "audio_engine_impl.hpp"

#include <gst/app/gstappsrc.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <vector>

namespace lollypop {

// ---------------------------------------------------------------------------
// appsrc callbacks (CachedStream transport). The app pushes cached chunks
// into appsrc synchronously on the GStreamer streaming thread.
// ---------------------------------------------------------------------------

void AudioEngine::Impl::on_appsrc_need_data(GstElement* /*appsrc*/,
                                            guint /*size*/,
                                            gpointer user_data) {
    Impl* impl = static_cast<Impl*>(user_data);
    if (!impl) return;
    impl->push_cached_chunk();
}

gboolean AudioEngine::Impl::on_appsrc_seek_data(GstElement* /*appsrc*/,
                                                guint64 offset,
                                                gpointer user_data) {
    Impl* impl = static_cast<Impl*>(user_data);
    if (!impl) return FALSE;
    std::lock_guard<std::mutex> lock(impl->next_track_mutex);
    if (!impl->cloud_source) return FALSE;
    // Reposition the read cursor; appsrc handles the pipeline flush/segment.
    impl->cloud_position_ = static_cast<uint64_t>(offset);
    return TRUE;
}

void AudioEngine::Impl::push_cached_chunk() {
    if (!appsrc) return;

    std::shared_ptr<CachedCloudSource> source;
    uint64_t offset = 0;
    {
        std::lock_guard<std::mutex> lock(next_track_mutex);
        source = cloud_source;
        offset = cloud_position_;
        if (!source) return;
    }

    // Read a chunk-sized block from the cloud source.
    constexpr size_t kPushSize = RemoteMediaRamCache::kDefaultChunkSize;
    std::vector<uint8_t> buffer;
    buffer.reserve(kPushSize);

    auto result = source->read_at(offset, kPushSize, buffer);
    if (result.bytes_read == 0) {
        if (result.eof) {
            bool current = false;
            {
                std::lock_guard<std::mutex> lock(next_track_mutex);
                current = cloud_source.get() == source.get() &&
                          cloud_position_ == offset;
            }
            if (current) {
                gst_app_src_end_of_stream(GST_APP_SRC(appsrc));
            }
        } else {
            // Transient read failure: back off to avoid a tight busy loop.
            g_usleep(10000); // 10ms
        }
        return;
    }

    GstBuffer* gst_buf = gst_buffer_new_allocate(nullptr, result.bytes_read,
                                                 nullptr);
    if (!gst_buf) return;
    GstMapInfo map;
    gst_buffer_map(gst_buf, &map, GST_MAP_WRITE);
    std::memcpy(map.data, buffer.data(), result.bytes_read);
    gst_buffer_unmap(gst_buf, &map);

    // Byte offsets for appsrc in BYTES format.
    GST_BUFFER_OFFSET(gst_buf) = offset;
    GST_BUFFER_OFFSET_END(gst_buf) = offset + result.bytes_read;

    GstFlowReturn ret = gst_app_src_push_buffer(GST_APP_SRC(appsrc), gst_buf);
    if (ret == GST_FLOW_OK) {
        bool current = false;
        {
            std::lock_guard<std::mutex> lock(next_track_mutex);
            // Only advance if we're still serving the same source/offset.
            if (cloud_source.get() == source.get() && cloud_position_ == offset) {
                cloud_position_ += result.bytes_read;
                current = true;
            }
        }
        // Chunk prefetching is owned by the controller's 3-song cache window.
        if (current && result.eof) {
            gst_app_src_end_of_stream(GST_APP_SRC(appsrc));
        }
    } else if (ret == GST_FLOW_EOS || ret == GST_FLOW_FLUSHING) {
        // Pipeline is done/flushing.
    } else {
        std::cerr << "AudioEngine: appsrc push failed (" << ret << ")" << std::endl;
    }
}

void AudioEngine::Impl::reset_cloud_source_for_load(const MediaSource& source) {
    auto& impl = *this;
    std::lock_guard<std::mutex> lock(impl.next_track_mutex);
    impl.cloud_source.reset();
    impl.cloud_position_ = 0;
    if (!source.content_id.empty()) {
        impl.cloud_source = std::make_shared<CachedCloudSource>(
            source.content_id, source.uri, source.total_size,
            RemoteMediaRamCache::kDefaultChunkSize,
            impl.ram_cache_, impl.disk_cache_, impl.transport_);
    }
}

} // namespace lollypop
