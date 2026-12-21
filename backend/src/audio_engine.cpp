/**
 * Lollypop C++ - Audio Engine Implementation
 * GStreamer-based audio playback with visualization support.
 *
 * Simple pipeline (no playbin wrapper, which caused heap-use-free crashes):
 *
 *   filesrc "filesrc" -- decodebin "decodebin" -- audioconvert -- audioresample
 *       -- tee "tee"
 *           |-- (src pad 1) -- queue "viz-queue" (leaky=downstream)
 *           |             -- audioconvert -- audioresample -- capsfilter
 *           |             -- appsink "viz-sink" (max-buffers=1, drop=true)
 *           |-- (src pad 2) -- queue "audio-queue"
 *           |             -- volume "audio-volume"
 *           |             -- autoaudiosink "audio-sink"
 *
 * Volume is controlled via a post-tee volume element on the output branch.
 */

#include "audio_engine.hpp"

#include <gst/gst.h>
#include <gst/audio/audio.h>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gio/gio.h>
#include <glib.h>
#include <unistd.h>
#include <iostream>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <optional>
#include <vector>
#include <atomic>

#include "remote/cached_cloud_source.hpp"
#include "remote/remote_media_cache.hpp"
#include "remote/remote_media_ram_cache.hpp"
#include "remote/remote_media_transport.hpp"

namespace lollypop {

struct AudioEngine::Impl {
    GstElement* pipeline = nullptr;
    GstElement* filesrc = nullptr;
    GstElement* appsrc = nullptr;
    GstElement* decodebin = nullptr;
    GstElement* audioconvert = nullptr;
    GstElement* audioresample = nullptr;
    GstElement* tee = nullptr;

    // Visualization branch
    GstElement* viz_queue = nullptr;
    GstElement* viz_audioconvert = nullptr;
    GstElement* viz_audioresample = nullptr;
    GstElement* viz_capsfilter = nullptr;
    GstElement* appsink = nullptr;

    // Audio output branch
    GstElement* audio_queue = nullptr;
    GstElement* volume_element = nullptr;
    GstElement* autoaudiosink = nullptr;

    // Requested tee source pads
    GstPad* tee_viz_pad = nullptr;
    GstPad* tee_audio_pad = nullptr;

    guint bus_watch_id = 0;
    guint position_timeout_id = 0;

    // The appsink "new-sample" handler runs on a GStreamer streaming thread.
    // It must never dereference Impl: shutdown() can destroy Impl while a
    // sample is being processed. The handler therefore holds a shared_ptr to
    // this independent state; the signal closure owns the rest.
    struct VizCallbackState {
        std::mutex mutex;
        std::function<void(const float*, size_t)> cb;
    };
    struct VizSignalData {
        std::shared_ptr<VizCallbackState> state;
    };

    // Callback storage (protected by callback_mutex for thread safety)
    std::mutex callback_mutex;
    std::function<void(double position, double duration)> position_cb;
    std::function<void(PlaybackState)> state_cb;
    std::function<void()> eos_cb;
    std::function<void(const std::string&)> error_cb;
    std::function<void(const std::string&)> track_swapped_cb;
    std::shared_ptr<VizCallbackState> viz_state =
        std::make_shared<VizCallbackState>();
    // Owned by the appsink signal closure (freed by its GDestroyNotify).
    VizSignalData* viz_signal_data = nullptr;

    // Playback state
    PlaybackState current_state = PlaybackState::Stopped;
    bool buffering = false;
    PlaybackState state_before_buffering = PlaybackState::Stopped;
    double volume_ = 0.7;
    std::string output_device;  // pulsesink "device"; empty = system default
    bool initialized = false;

    // Generation token for load/seek operations
    std::atomic<uint64_t> load_generation{0};
    std::atomic<uint64_t> seek_generation{0};
    std::atomic<gint64> pending_seek_position{0};
    std::atomic<bool> seek_pending{false};

    // Audio pad linked flag
    bool audio_pad_linked = false;

    // Last loaded file path for error recovery
    std::string last_loaded_file;

    // [NEW] Asynchronous load context (spec 5.3/5.6). Guarded by
    // callback_mutex. request_id == load_generation value for this load.
    enum class LoadStage { None, WaitingForNull, Prerolling, Ready, Failed, Cancelled };
    struct LoadContext {
        uint64_t request_id = 0;
        MediaSource source;
        LoadOptions options;
        LoadStage stage = LoadStage::None;
    };
    LoadContext load_ctx;
    MediaTransport current_transport = MediaTransport::LocalFile;
    bool pipeline_built_for_transport = false;
    std::shared_ptr<CachedCloudSource> cloud_source;
    uint64_t cloud_position_ = 0;
    RemoteMediaRamCache* ram_cache_ = nullptr;
    RemoteMediaCache* disk_cache_ = nullptr;
    RemoteMediaTransport* transport_ = nullptr;
    std::shared_ptr<CachedCloudSource> preloaded_source;

    // Negotiated audio format (from decodebin caps / sink caps).
    int source_sample_rate = 0;
    int source_channels = 0;
    std::string source_format;  // e.g. "S16LE", "S24LE", "F32LE"
    bool bit_perfect_mode = false;
    std::function<void(uint64_t, LoadState, const std::string&)> load_state_cb;
    std::function<void(int)> buffering_progress_cb;
    // Shared callback state so idle-posted notifications never dereference a
    // destroyed AudioEngine (same pattern as VizCallbackState).
    struct LoadCallbackState {
        std::mutex mutex;
        std::function<void(uint64_t, LoadState, const std::string&)> cb;
    };
    std::shared_ptr<LoadCallbackState> load_cb_state =
        std::make_shared<LoadCallbackState>();
    void emit_load_state(uint64_t request_id, LoadState state, const std::string& error);
    void queue_load_notification(uint64_t request_id, LoadState state,
                                  const std::string& error);
    void apply_source_location(const MediaSource& source);
    bool build_pipeline_for(const MediaSource& source);

    // Gapless playback support
    bool gapless_enabled = false;
    std::string next_file_path;
    std::atomic<bool> next_track_ready{false};
    std::mutex next_track_mutex;
    GstElement* next_filesrc = nullptr;
    GstElement* next_decodebin = nullptr;
    GstPad* next_decodebin_pad = nullptr;
    bool next_audio_pad_linked = false;
    std::atomic<bool> track_swapped_pending{false};
    std::string swapped_file_path;

    static gboolean bus_callback(GstBus* bus, GstMessage* msg, gpointer user_data);
    static gboolean position_timeout(gpointer user_data);
    void handle_message(GstMessage* msg);
    void update_position();
    bool set_gst_state(PlaybackState state);

    void remove_sources();
    bool build_pipeline(const std::string& uri);
    bool build_pipeline_for_transport(MediaTransport transport, const std::string& location);
    void destroy_pipeline();
    void push_cached_chunk();
    static void on_decodebin_pad_added(GstElement* decodebin, GstPad* pad,
                                       gpointer user_data);
    static void on_appsrc_need_data(GstElement* appsrc, guint size,
                                    gpointer user_data);
    static gboolean on_appsrc_seek_data(GstElement* appsrc, guint64 offset,
                                        gpointer user_data);
    static GstFlowReturn on_viz_sample(GstAppSink* sink, gpointer user_data);
    GstPad* request_tee_pad(const char* pad_name);

    // Gapless: build the next track's decodebin+filesrc (preroll it)
    bool build_next_track(const std::string& file_path);
    void clear_next_track();
    // Called from the about-to-finish signal to swap in the next track
};

// ---------------------------------------------------------------------------
// Playback state transition table
// ---------------------------------------------------------------------------
constexpr bool kAllowedTransitions[5][5] = {
    // from Stopped
    { true,  true,  true,  false, true },
    // from Playing
    { true,  true,  true,  false, true },
    // from Paused
    { true,  true,  true,  false, true },
    // from Buffering
    { true,  true,  true,  false, true },
    // from Error
    { true,  false, false, false, true },
};

bool AudioEngine::Impl::set_gst_state(PlaybackState state) {
    {
        std::lock_guard<std::mutex> lock(callback_mutex);
        const size_t from = static_cast<size_t>(current_state);
        const size_t to = static_cast<size_t>(state);
        if (from >= 5 || to >= 5 || !kAllowedTransitions[from][to]) {
            std::cerr << "AudioEngine: Rejected state transition "
                      << static_cast<int>(current_state) << " -> "
                      << static_cast<int>(state) << std::endl;
            return false;
        }
    }

    GstState gst_state;
    switch (state) {
        case PlaybackState::Playing:
            gst_state = GST_STATE_PLAYING;
            break;
        case PlaybackState::Paused:
            gst_state = GST_STATE_PAUSED;
            break;
        case PlaybackState::Stopped:
            gst_state = GST_STATE_NULL;
            break;
        case PlaybackState::Buffering:
        case PlaybackState::Error:
            return false;
    }

    GstStateChangeReturn ret =
        gst_element_set_state(GST_ELEMENT(pipeline), gst_state);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        std::cerr << "AudioEngine: Failed to set pipeline state to "
                  << static_cast<int>(state) << std::endl;
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(callback_mutex);
        current_state = state;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------

void AudioEngine::Impl::remove_sources() {
    if (position_timeout_id) {
        g_source_remove(position_timeout_id);
        position_timeout_id = 0;
    }
    if (bus_watch_id) {
        g_source_remove(bus_watch_id);
        bus_watch_id = 0;
    }
}

AudioEngine::AudioEngine() : impl_(std::make_unique<Impl>()) {}

AudioEngine::~AudioEngine() {
    shutdown();
}

bool AudioEngine::initialize() {
    if (!gst_is_initialized()) {
        gst_init(nullptr, nullptr);
    }

    Impl* impl = impl_.get();
    if (impl->initialized) {
        return true;
    }

    // Lazy initialization: only initialize GStreamer, don't create pipeline yet.
    // Pipeline will be created on first load_track() call.

    impl->initialized = true;
    impl->current_state = PlaybackState::Stopped;
    return true;
}

void AudioEngine::shutdown() {
    Impl* impl = impl_.get();
    if (!impl) return;

    // Stop any ongoing playback first
    if (impl->pipeline) {
        gst_element_set_state(GST_ELEMENT(impl->pipeline), GST_STATE_NULL);
        // Wait for the state change to complete (with timeout)
        GstState state, pending;
        gst_element_get_state(GST_ELEMENT(impl->pipeline), &state, &pending, 2 * GST_SECOND);
    }

    // Remove the position timer and bus watch first so no more callbacks fire.
    impl->remove_sources();

    // Disconnect appsink callbacks before tearing down the pipeline. The
    // visualization handler is connected with the Impl pointer as its data,
    // not the AudioEngine pointer, so both data keys are cleared.
    if (impl->appsink) {
        g_signal_handlers_disconnect_by_data(impl->appsink, this);
        g_signal_handlers_disconnect_by_data(impl->appsink, impl);
        if (impl->viz_signal_data) {
            // Runs the closure's GDestroyNotify; no streaming callback can
            // touch the shared state after this point.
            g_signal_handlers_disconnect_by_data(impl->appsink,
                                                 impl->viz_signal_data);
            impl->viz_signal_data = nullptr;
        }
        g_object_set(impl->appsink, "emit-signals", FALSE, nullptr);
    }

    // Disconnect decodebin pad-added handler
    if (impl->decodebin) {
        g_signal_handlers_disconnect_by_func(impl->decodebin,
                                             reinterpret_cast<gpointer>(
                                                 G_CALLBACK(Impl::on_decodebin_pad_added)),
                                             impl);
    }

    // Destroy the pipeline (releases requested tee pads, unrefs elements).
    impl->destroy_pipeline();

    // Reset callbacks.
    {
        std::lock_guard<std::mutex> lock(impl->callback_mutex);
        impl->position_cb = nullptr;
        impl->state_cb = nullptr;
        impl->eos_cb = nullptr;
        impl->error_cb = nullptr;
        impl->track_swapped_cb = nullptr;
        impl->load_state_cb = nullptr;
        impl->buffering_progress_cb = nullptr;
        impl->load_ctx.stage = Impl::LoadStage::Cancelled;
    }
    {
        std::lock_guard<std::mutex> viz_lock(impl->viz_state->mutex);
        impl->viz_state->cb = nullptr;
    }
    {
        std::lock_guard<std::mutex> load_lock(impl->load_cb_state->mutex);
        impl->load_cb_state->cb = nullptr;
    }

    impl->current_state = PlaybackState::Stopped;
    impl->initialized = false;
}

// ---------------------------------------------------------------------------
// Pipeline construction
// ---------------------------------------------------------------------------

void AudioEngine::Impl::on_decodebin_pad_added(GstElement* /*decodebin*/,
                                               GstPad* new_pad,
                                               gpointer user_data) {
    Impl* impl = static_cast<Impl*>(user_data);

    // Check if this pad has audio caps
    GstCaps* caps = gst_pad_get_current_caps(new_pad);
    if (!caps) {
        caps = gst_pad_query_caps(new_pad, nullptr);
    }

    bool is_audio = false;
    if (caps) {
        GstStructure* s = gst_caps_get_structure(caps, 0);
        if (s) {
            const gchar* name = gst_structure_get_name(s);
            if (g_str_has_prefix(name, "audio/")) {
                is_audio = true;
            }
        }
    }

    if (!is_audio) {
        std::cerr << "AudioEngine: Ignoring non-audio pad from decodebin" << std::endl;
        if (caps) gst_caps_unref(caps);
        return;
    }

    // Extract source format from decodebin caps for diagnostics/bit-perfect.
    if (caps) {
        GstStructure* s = gst_caps_get_structure(caps, 0);
        if (s) {
            const gchar* fmt = gst_structure_get_string(s, "format");
            if (fmt && *fmt) {
                impl->source_format = fmt;
            } else {
                const gchar* name = gst_structure_get_name(s);
                impl->source_format = name ? name : "";
            }
            int rate = 0, ch = 0;
            gst_structure_get_int(s, "rate", &rate);
            gst_structure_get_int(s, "channels", &ch);
            impl->source_sample_rate = rate;
            impl->source_channels = ch;
        }
    }

    GstPad* sink_pad =
        gst_element_get_static_pad(impl->audioconvert, "sink");
    if (!sink_pad) {
        std::cerr << "AudioEngine: Failed to get audioconvert sink pad"
                  << std::endl;
        if (caps) gst_caps_unref(caps);
        return;
    }

    if (gst_pad_link(new_pad, sink_pad) != GST_PAD_LINK_OK) {
        std::cerr << "AudioEngine: Failed to link decodebin to audioconvert"
                  << std::endl;
    } else {
        impl->audio_pad_linked = true;
    }
    gst_object_unref(sink_pad);
    if (caps) gst_caps_unref(caps);
}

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
            if (current) g_signal_emit_by_name(appsrc, "end-of-stream", nullptr);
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
        if (current && result.eof) {
            g_signal_emit_by_name(appsrc, "end-of-stream", nullptr);
        }
    } else if (ret == GST_FLOW_EOS || ret == GST_FLOW_FLUSHING) {
        // Pipeline is done/flushing.
    } else {
        std::cerr << "AudioEngine: appsrc push failed (" << ret << ")" << std::endl;
    }
}

bool AudioEngine::Impl::build_pipeline(const std::string& uri) {
    // Create the top-level pipeline bin first: every element below is added
    // to it. Without this the add/link calls operate on a null bin.
    pipeline = gst_pipeline_new("lollypop-pipeline");
    if (!pipeline) {
        std::cerr << "AudioEngine: Failed to create pipeline" << std::endl;
        return false;
    }

    // Source element: filesrc (local), souphttpsrc (HTTP), or appsrc
    // (cached stream). [NEW transport].
    if (current_transport == MediaTransport::CachedStream) {
        appsrc = gst_element_factory_make("appsrc", "source");
        if (!appsrc) {
            std::cerr << "AudioEngine: Failed to create appsrc element" << std::endl;
            return false;
        }
        // Seekable byte stream: the app pushes data via push_cached_chunk().
        g_object_set(appsrc, "stream-type", GST_APP_STREAM_TYPE_SEEKABLE,
                     "format", GST_FORMAT_BYTES, nullptr);
        g_signal_connect(appsrc, "need-data",
                         G_CALLBACK(Impl::on_appsrc_need_data), this);
        g_signal_connect(appsrc, "seek-data",
                         G_CALLBACK(Impl::on_appsrc_seek_data), this);
        // Start not-linked; link to decodebin after caps are known.
    } else {
        const char* src_factory =
            current_transport == MediaTransport::HttpStream ? "souphttpsrc" : "filesrc";
        filesrc = gst_element_factory_make(src_factory, "source");
        if (!filesrc) {
            // Fall back to filesrc so local playback is never lost because the
            // HTTP plugin is absent on a deployment machine.
            if (current_transport == MediaTransport::HttpStream) {
                std::cerr << "AudioEngine: souphttpsrc unavailable, falling back to filesrc"
                          << std::endl;
                filesrc = gst_element_factory_make("filesrc", "source");
            }
        }
        if (!filesrc) {
            std::cerr << "AudioEngine: Failed to create source element" << std::endl;
            return false;
        }
        g_object_set(filesrc, "location", uri.c_str(), nullptr);
        if (current_transport == MediaTransport::HttpStream &&
            g_object_class_find_property(G_OBJECT_GET_CLASS(filesrc), "timeout") != nullptr) {
            g_object_set(filesrc, "timeout", 30, nullptr);
        }
    }
    pipeline_built_for_transport = true;

    // decodebin
    decodebin = gst_element_factory_make("decodebin", "decodebin");
    if (!decodebin) {
        std::cerr << "AudioEngine: Failed to create decodebin" << std::endl;
        return false;
    }
    g_signal_connect(decodebin, "pad-added",
                     G_CALLBACK(on_decodebin_pad_added), this);

    // Common elements
    audioconvert = gst_element_factory_make("audioconvert", "audioconvert");
    audioresample = gst_element_factory_make("audioresample",
                                             "audioresample");
    tee = gst_element_factory_make("tee", "tee");

    // Visualization branch elements
    viz_queue = gst_element_factory_make("queue", "viz-queue");
    viz_audioconvert = gst_element_factory_make("audioconvert",
                                                "viz-audioconvert");
    viz_audioresample = gst_element_factory_make("audioresample",
                                                 "viz-audioresample");
    viz_capsfilter = gst_element_factory_make("capsfilter",
                                              "viz-capsfilter");
    appsink = gst_element_factory_make("appsink", "viz-sink");

    // Audio output branch elements
    audio_queue = gst_element_factory_make("queue", "audio-queue");
    volume_element = gst_element_factory_make("volume", "audio-volume");
    // Use pulsesink directly: autoaudiosink falls back to fakesink in some
    // environments (no real audio device detected), producing silent playback.
    autoaudiosink = gst_element_factory_make("pulsesink", "audio-output");
    if (!autoaudiosink) {
        // Fallback to autoaudiosink if pulsesink is unavailable.
        autoaudiosink = gst_element_factory_make("autoaudiosink",
                                                 "audio-output");
    }

    // Route to the requested sink (system default when empty). Only
    // elements exposing a "device" property (pulsesink) accept this.
    if (autoaudiosink && !output_device.empty() &&
        g_object_class_find_property(G_OBJECT_GET_CLASS(autoaudiosink),
                                     "device") != nullptr) {
        g_object_set(autoaudiosink, "device", output_device.c_str(),
                     nullptr);
    }

    // Validate all elements
    if (!filesrc || !decodebin || !audioconvert || !audioresample || !tee ||
        !viz_queue || !viz_audioconvert || !viz_audioresample ||
        !viz_capsfilter || !appsink || !audio_queue || !volume_element ||
        !autoaudiosink) {
        std::cerr << "AudioEngine: Failed to create one or more elements"
                  << std::endl;
        return false;
    }

    // Add all elements to the pipeline.
    if (current_transport == MediaTransport::CachedStream) {
        gst_bin_add_many(GST_BIN(pipeline),
                         appsrc, decodebin, audioconvert, audioresample, tee,
                         viz_queue, viz_audioconvert, viz_audioresample,
                         viz_capsfilter, appsink, audio_queue, volume_element,
                         autoaudiosink, nullptr);
    } else {
        gst_bin_add_many(GST_BIN(pipeline),
                         filesrc, decodebin, audioconvert, audioresample, tee,
                         viz_queue, viz_audioconvert, viz_audioresample,
                         viz_capsfilter, appsink, audio_queue, volume_element,
                         autoaudiosink, nullptr);
    }

    // Link the static chain: source -> decodebin -> audioconvert ->
    // audioresample -> tee
    // Note: decodebin's source pads are added dynamically, so we link
    // source -> decodebin now, and decodebin -> audioconvert via
    // the pad-added signal.
    GstElement* source_element =
        (current_transport == MediaTransport::CachedStream) ? appsrc : filesrc;
    if (!source_element) {
        std::cerr << "AudioEngine: No source element to link" << std::endl;
        return false;
    }
    if (!gst_element_link(source_element, decodebin)) {
        std::cerr << "AudioEngine: Failed to link source to decodebin"
                  << std::endl;
        return false;
    }
    if (!gst_element_link(audioconvert, audioresample)) {
        std::cerr << "AudioEngine: Failed to link audioconvert to "
                     "audioresample"
                  << std::endl;
        return false;
    }
    if (!gst_element_link(audioresample, tee)) {
        std::cerr << "AudioEngine: Failed to link audioresample to tee"
                  << std::endl;
        return false;
    }

    // Visualization branch: viz_queue -> viz_audioconvert ->
    // viz_audioresample -> viz_capsfilter -> appsink.
    if (!gst_element_link_many(viz_queue, viz_audioconvert,
                               viz_audioresample, viz_capsfilter,
                               appsink, nullptr)) {
        std::cerr << "AudioEngine: Failed to link visualization branch"
                  << std::endl;
        return false;
    }

    // Audio output branch: audio_queue -> volume_element -> autoaudiosink.
    if (!gst_element_link_many(audio_queue, volume_element,
                               autoaudiosink, nullptr)) {
        std::cerr << "AudioEngine: Failed to link audio output branch"
                  << std::endl;
        return false;
    }

    // Configure the visualization queue to drop buffers when the visualizer
    // lags.
    g_object_set(viz_queue, "leaky", 2, nullptr);

    // Configure appsink: pull-based, emit signals, single buffered, drop.
    g_object_set(appsink, "emit-signals", TRUE, nullptr);
    g_object_set(appsink, "max-buffers", 1, nullptr);
    g_object_set(appsink, "drop", TRUE, nullptr);
    g_object_set(appsink, "sync", FALSE, nullptr);
    g_object_set(appsink, "async", FALSE, nullptr);
    // Feed the visualizer from the appsink branch. The handler runs on the
    // streaming thread, converts interleaved S16 stereo to mono float, then
    // hands the samples to VisualizerEngine (via set_viz_samples_callback).
    // The handler receives closure-owned data, not Impl, so a streaming
    // callback can never touch a destroyed AudioEngine.
    viz_signal_data = new VizSignalData{viz_state};
    g_signal_connect_data(appsink, "new-sample",
                          G_CALLBACK(on_viz_sample), viz_signal_data,
                          [](gpointer data, GClosure*) {
                              delete static_cast<VizSignalData*>(data);
                          },
                          GConnectFlags(0));

    // Set the post-tee volume to the initial level.
    g_object_set(volume_element, "volume", volume_, nullptr);

    // Negotiate visualization caps.
    GstCaps* caps = gst_caps_new_simple(
        "audio/x-raw",
        "format", G_TYPE_STRING, "S16LE",
        "rate", G_TYPE_INT, 44100,
        "channels", G_TYPE_INT, 2,
        "layout", G_TYPE_STRING, "interleaved",
        nullptr);
    if (!caps) {
        std::cerr << "AudioEngine: Failed to create visualization caps"
                  << std::endl;
        return false;
    }
    g_object_set(viz_capsfilter, "caps", caps, nullptr);
    gst_caps_unref(caps);


    // Request two separate source pads from the tee.
    tee_viz_pad = request_tee_pad("src_%u");
    tee_audio_pad = request_tee_pad("src_%u");
    if (!tee_viz_pad || !tee_audio_pad) {
        std::cerr << "AudioEngine: Failed to request tee source pads"
                  << std::endl;
        return false;
    }

    // Link tee's viz source pad to viz_queue's sink pad.
    GstPad* viz_queue_sink = gst_element_get_static_pad(viz_queue, "sink");
    if (!viz_queue_sink) {
        std::cerr << "AudioEngine: Failed to get viz queue sink pad"
                  << std::endl;
        return false;
    }
    if (gst_pad_link(tee_viz_pad, viz_queue_sink) != GST_PAD_LINK_OK) {
        std::cerr << "AudioEngine: Failed to link tee to viz queue"
                  << std::endl;
        gst_object_unref(viz_queue_sink);
        return false;
    }
    gst_object_unref(viz_queue_sink);

    // Link tee's audio source pad to audio_queue's sink pad.
    GstPad* audio_queue_sink =
        gst_element_get_static_pad(audio_queue, "sink");
    if (!audio_queue_sink) {
        std::cerr << "AudioEngine: Failed to get audio queue sink pad"
                  << std::endl;
        return false;
    }
    if (gst_pad_link(tee_audio_pad, audio_queue_sink) != GST_PAD_LINK_OK) {
        std::cerr << "AudioEngine: Failed to link tee to audio queue"
                  << std::endl;
        gst_object_unref(audio_queue_sink);
        return false;
    }
    gst_object_unref(audio_queue_sink);

    return true;
}

void AudioEngine::Impl::emit_load_state(uint64_t request_id, LoadState state,
                                        const std::string& error) {
    std::function<void(uint64_t, LoadState, const std::string&)> cb;
    {
        std::lock_guard<std::mutex> lock(load_cb_state->mutex);
        cb = load_cb_state->cb;
    }
    if (cb) cb(request_id, state, error);
}

void AudioEngine::Impl::queue_load_notification(uint64_t request_id, LoadState state,
                                                const std::string& error) {
    struct Payload {
        std::shared_ptr<LoadCallbackState> st;
        uint64_t id;
        LoadState state;
        std::string error;
    };
    auto* payload = new Payload{load_cb_state, request_id, state, error};
    g_idle_add_full(G_PRIORITY_DEFAULT, [](gpointer data) -> gboolean {
        auto* p = static_cast<Payload*>(data);
        std::function<void(uint64_t, LoadState, const std::string&)> cb;
        {
            std::lock_guard<std::mutex> lock(p->st->mutex);
            cb = p->st->cb;
        }
        if (cb) cb(p->id, p->state, p->error);
        delete p;
        return G_SOURCE_REMOVE;
    }, payload, nullptr);
}

void AudioEngine::Impl::apply_source_location(const MediaSource& source) {
    if (source.transport == MediaTransport::CachedStream) return;
    if (!filesrc) return;
    if (source.transport == MediaTransport::LocalFile &&
        source.uri.rfind("file://", 0) == 0) {
        std::string path = source.uri.substr(7);
        g_object_set(filesrc, "location", path.c_str(), nullptr);
    } else {
        g_object_set(filesrc, "location", source.uri.c_str(), nullptr);
    }
}

bool AudioEngine::Impl::build_pipeline_for(const MediaSource& source) {
    current_transport = source.transport;
    pipeline_built_for_transport = false;
    if (!build_pipeline(source.uri)) {
        destroy_pipeline();
        return false;
    }
    return true;
}

GstFlowReturn AudioEngine::Impl::on_viz_sample(GstAppSink* sink,
                                               gpointer user_data) {
    auto* data = static_cast<VizSignalData*>(user_data);
    if (!data || !data->state) return GST_FLOW_EOS;
    // Copy the shared state before doing any work: from here on this callback
    // is independent of Impl's lifetime.
    const auto state = data->state;
    GstSample* sample = gst_app_sink_pull_sample(sink);
    if (!sample) {
        return gst_app_sink_is_eos(sink) ? GST_FLOW_EOS : GST_FLOW_ERROR;
    }

    GstBuffer* buffer = gst_sample_get_buffer(sample);
    GstMapInfo map;
    if (buffer && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        // The capsfilter negotiates S16LE, 2 channels, interleaved. Mix down
        // to mono float because the FFT consumes a single channel.
        const auto* pcm = reinterpret_cast<const gint16*>(map.data);
        const std::size_t frames = map.size / (sizeof(gint16) * 2);
        std::vector<float> mono(frames);
        for (std::size_t i = 0; i < frames; ++i) {
            mono[i] = 0.5f *
                      (static_cast<float>(pcm[2 * i]) +
                       static_cast<float>(pcm[2 * i + 1])) /
                      32768.0f;
        }

        std::function<void(const float*, size_t)> cb;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            cb = state->cb;
        }
        if (cb && !mono.empty()) cb(mono.data(), mono.size());

        gst_buffer_unmap(buffer, &map);
    }

    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

void AudioEngine::Impl::destroy_pipeline() {
    // Release requested tee pads before destroying the pipeline.
    // Requested pads hold an extra reference that must be released.
    if (tee && tee_viz_pad) {
        gst_element_release_request_pad(tee, tee_viz_pad);
        gst_object_unref(tee_viz_pad);
        tee_viz_pad = nullptr;
    }
    if (tee && tee_audio_pad) {
        gst_element_release_request_pad(tee, tee_audio_pad);
        gst_object_unref(tee_audio_pad);
        tee_audio_pad = nullptr;
    }

    if (pipeline) {
        gst_element_set_state(GST_ELEMENT(pipeline), GST_STATE_NULL);
        gst_object_unref(pipeline);
        pipeline = nullptr;
    }

    filesrc = nullptr;
    decodebin = nullptr;
    audioconvert = nullptr;
    audioresample = nullptr;
    tee = nullptr;
    viz_queue = nullptr;
    viz_audioconvert = nullptr;
    viz_audioresample = nullptr;
    viz_capsfilter = nullptr;
    appsink = nullptr;
    // The signal closure owns and frees this data via its destroy notify.
    viz_signal_data = nullptr;
    audio_queue = nullptr;
    volume_element = nullptr;
    autoaudiosink = nullptr;
    tee_viz_pad = nullptr;
    tee_audio_pad = nullptr;

    {
        std::lock_guard<std::mutex> lock(next_track_mutex);
        appsrc = nullptr;
        cloud_source.reset();
        cloud_position_ = 0;
        preloaded_source.reset();

        // Clear gapless state
        next_file_path.clear();
        next_track_ready.store(false);
        next_decodebin = nullptr;
        next_filesrc = nullptr;
        next_decodebin_pad = nullptr;
        next_audio_pad_linked = false;
    }
}

GstPad* AudioEngine::Impl::request_tee_pad(const char* pad_name) {
    GstPad* pad = gst_element_request_pad_simple(tee, pad_name);
    if (!pad) {
        pad = gst_element_get_request_pad(tee, pad_name);
    }
    return pad;
}

// ---------------------------------------------------------------------------
// Gapless playback implementation
// ---------------------------------------------------------------------------

bool AudioEngine::Impl::build_next_track(const std::string& /*file_path*/) {
    // Kept for API compatibility; use preload_next_track(MediaSource) instead.
    clear_next_track();
    return false;
}

void AudioEngine::Impl::clear_next_track() {
    if (next_decodebin) {
        gst_element_set_state(GST_ELEMENT(next_decodebin), GST_STATE_NULL);
        if (pipeline) gst_bin_remove(GST_BIN(pipeline), next_decodebin);
        gst_object_unref(next_decodebin);
        next_decodebin = nullptr;
    }
    if (next_filesrc) {
        gst_element_set_state(GST_ELEMENT(next_filesrc), GST_STATE_NULL);
        gst_bin_remove(GST_BIN(pipeline), next_filesrc);
        gst_object_unref(next_filesrc);
        next_filesrc = nullptr;
    }
    next_decodebin_pad = nullptr;
    next_audio_pad_linked = false;
    next_track_ready.store(false);
    next_file_path.clear();
    preloaded_source.reset();
}


// ---------------------------------------------------------------------------
// Playback control
// ---------------------------------------------------------------------------

bool AudioEngine::load_track(const std::string& file_path) {
    Impl* impl = impl_.get();
    if (!impl) return false;

    if (file_path.empty()) {
        std::cerr << "AudioEngine: Empty file path" << std::endl;
        return false;
    }

    if (access(file_path.c_str(), F_OK) != 0) {
        std::cerr << "AudioEngine: File does not exist: " << file_path
                  << std::endl;
        return false;
    }

    // Lazy pipeline creation: build pipeline on first load.
    if (!impl->pipeline) {
        if (!impl->build_pipeline(file_path)) {
            // Tear down any partially built elements so a retry can rebuild.
            impl->destroy_pipeline();
            return false;
        }
        // Bus watch for messages.
        impl->remove_sources();
        GstBus* bus = gst_pipeline_get_bus(GST_PIPELINE(impl->pipeline));
        impl->bus_watch_id = gst_bus_add_watch(bus, Impl::bus_callback, this);
        gst_object_unref(bus);

        // Position polling timer (33ms ~= 30fps) for smooth karaoke fill.
        impl->position_timeout_id = g_timeout_add(33, Impl::position_timeout,
                                                  this);

        impl->current_state = PlaybackState::Stopped;
    }

    // Increment load generation to invalidate any pending callbacks
    uint64_t gen = ++impl->load_generation;

    // Clear any preloaded next track (manual load invalidates it).
    {
        std::lock_guard<std::mutex> lock(impl->next_track_mutex);
        impl->clear_next_track();
        impl->track_swapped_pending.store(false);
        impl->swapped_file_path.clear();
    }

    // Stop the pipeline first if it's running - wait for NULL to settle
    GstStateChangeReturn ret = gst_element_set_state(GST_ELEMENT(impl->pipeline), GST_STATE_NULL);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        std::cerr << "AudioEngine: Failed to set pipeline to NULL" << std::endl;
        return false;
    }
    // Wait for the NULL state transition to complete
    GstState state, pending;
    ret = gst_element_get_state(GST_ELEMENT(impl->pipeline), &state, &pending, 2 * GST_SECOND);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        std::cerr << "AudioEngine: Failed to reach NULL state" << std::endl;
        return false;
    }

    // Check if generation changed (new load started)
    if (gen != impl->load_generation) {
        return false;
    }

    // Reset audio pad linked flag for new track
    impl->audio_pad_linked = false;

    // Set the file path on filesrc (filesrc expects a local path, not a URI).
    g_object_set(impl->filesrc, "location", file_path.c_str(), nullptr);

    // Move to PAUSED to preroll.
    ret = gst_element_set_state(GST_ELEMENT(impl->pipeline), GST_STATE_PAUSED);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        std::cerr << "AudioEngine: Failed to preroll track: " << file_path
                  << std::endl;
        return false;
    }

    // Wait for preroll to complete (or async)
    ret = gst_element_get_state(GST_ELEMENT(impl->pipeline), &state, &pending, 5 * GST_SECOND);

    // Check if generation changed while waiting
    if (gen != impl->load_generation) {
        return false;
    }

    switch (ret) {
        case GST_STATE_CHANGE_SUCCESS:
            // Preroll completed synchronously
            break;
        case GST_STATE_CHANGE_ASYNC:
            // Still prerolling - will complete via ASYNC_DONE
            break;
        case GST_STATE_CHANGE_NO_PREROLL:
            // Live source - treat as success
            break;
        case GST_STATE_CHANGE_FAILURE:
        default:
            std::cerr << "AudioEngine: Preroll failed for: " << file_path
                      << std::endl;
            return false;
    }

    // Verify we have a valid audio stream (audio pad was linked)
    if (!impl->audio_pad_linked) {
        // Wait a bit more for decodebin to process
        ret = gst_element_get_state(GST_ELEMENT(impl->pipeline), &state, &pending, 2 * GST_SECOND);
        if (!impl->audio_pad_linked) {
            std::cerr << "AudioEngine: No audio stream found in: " << file_path
                      << std::endl;
            return false;
        }
    }

    // Query duration to verify the track is playable
    gint64 duration_ns = 0;
    if (!gst_element_query_duration(GST_ELEMENT(impl->pipeline),
                                    GST_FORMAT_TIME, &duration_ns) || duration_ns <= 0) {
        std::cerr << "AudioEngine: Could not query duration for: " << file_path
                  << std::endl;
        return false;
    }

    StateCallback state_cb_copy;
    {
        std::lock_guard<std::mutex> lock(impl->callback_mutex);
        impl->current_state = PlaybackState::Paused;
        impl->last_loaded_file = file_path;  // Store for error recovery
        state_cb_copy = impl->state_cb;
    }
    if (state_cb_copy) state_cb_copy(impl->current_state);

    return true;
}

uint64_t AudioEngine::load_source(const MediaSource& source,
                                  const LoadOptions& options) {
    Impl* impl = impl_.get();
    if (!impl || !impl->initialized) return 0;
    if (source.uri.empty()) return 0;
    if (source.transport == MediaTransport::LocalFile) {
        std::string path = source.uri;
        if (path.rfind("file://", 0) == 0) path = path.substr(7);
        if (access(path.c_str(), F_OK) != 0) {
            std::cerr << "AudioEngine: Local source does not exist: " << path << std::endl;
            return 0;
        }
    }

    const uint64_t request_id = ++impl->load_generation;
    MediaSource stored = source;
    {
        std::lock_guard<std::mutex> lock(impl->next_track_mutex);
        impl->clear_next_track();
        impl->track_swapped_pending.store(false);
        impl->swapped_file_path.clear();
    }
    // Supersede any active load.
    {
        std::lock_guard<std::mutex> lock(impl->callback_mutex);
        if (impl->load_ctx.stage == Impl::LoadStage::WaitingForNull ||
            impl->load_ctx.stage == Impl::LoadStage::Prerolling ||
            impl->load_ctx.stage == Impl::LoadStage::Ready) {
            const uint64_t old_id = impl->load_ctx.request_id;
            impl->load_ctx.stage = Impl::LoadStage::Cancelled;
            impl->queue_load_notification(old_id, LoadState::Cancelled, {});
        }
        impl->load_ctx.request_id = request_id;
        impl->load_ctx.source = stored;
        impl->load_ctx.options = options;
        impl->load_ctx.stage = Impl::LoadStage::WaitingForNull;
    }

    const bool need_rebuild =
        !impl->pipeline ||
        !impl->pipeline_built_for_transport ||
        impl->current_transport != source.transport;
    if (need_rebuild) {
        if (impl->pipeline) impl->destroy_pipeline();
        impl->current_transport = source.transport;
        std::string location = source.uri;
        if (!impl->build_pipeline(location)) {
            impl->destroy_pipeline();
            std::lock_guard<std::mutex> lock(impl->callback_mutex);
            impl->load_ctx.stage = Impl::LoadStage::Failed;
            impl->queue_load_notification(request_id, LoadState::Failed,
                                          "failed to build pipeline");
            return request_id;
        }
        impl->remove_sources();
        GstBus* bus = gst_pipeline_get_bus(GST_PIPELINE(impl->pipeline));
        impl->bus_watch_id = gst_bus_add_watch(bus, Impl::bus_callback, this);
        gst_object_unref(bus);
        impl->position_timeout_id = g_timeout_add(33, Impl::position_timeout, this);

        {
            std::lock_guard<std::mutex> lock(impl->callback_mutex);
            impl->current_state = PlaybackState::Stopped;
        }
    }

    // The appsrc pipeline can be reused across tracks with the same transport,
    // so (re)create the read-through source on every CachedStream load.
    if (source.transport == MediaTransport::CachedStream) {
        std::lock_guard<std::mutex> lock(impl->next_track_mutex);
        impl->cloud_source.reset();
        impl->cloud_position_ = 0;
        if (!source.content_id.empty()) {
            impl->cloud_source = std::make_shared<CachedCloudSource>(
                source.content_id, source.uri, source.total_size,
                RemoteMediaRamCache::kDefaultChunkSize,
                impl->ram_cache_, impl->disk_cache_, impl->transport_);
        }
    }

    {
        std::lock_guard<std::mutex> lock(impl->callback_mutex);
        impl->audio_pad_linked = false;
        impl->last_loaded_file =
            source.transport == MediaTransport::LocalFile ? source.uri : std::string{};
    }
    impl->queue_load_notification(request_id, LoadState::Loading, {});
    // Async transition to NULL; completion driven by bus STATE_CHANGED.
    // A freshly built (or already stopped) pipeline is already in NULL and
    // posts no STATE_CHANGED, so proceed to preroll directly in that case.
    gst_element_set_state(GST_ELEMENT(impl->pipeline), GST_STATE_NULL);
    {
        GstState cur = GST_STATE_NULL;
        bool at_null = gst_element_get_state(GST_ELEMENT(impl->pipeline), &cur, nullptr, 0) !=
                           GST_STATE_CHANGE_FAILURE &&
                       cur == GST_STATE_NULL;
        if (at_null) {
            Impl::LoadContext ctx;
            {
                std::lock_guard<std::mutex> lock(impl->callback_mutex);
                ctx = impl->load_ctx;
            }
            if (ctx.stage == Impl::LoadStage::WaitingForNull &&
                ctx.request_id == request_id) {
                impl->apply_source_location(ctx.source);
                impl->audio_pad_linked = false;
                {
                    std::lock_guard<std::mutex> lock(impl->callback_mutex);
                    if (impl->load_ctx.request_id == request_id) {
                        impl->load_ctx.stage = Impl::LoadStage::Prerolling;
                    }
                }
                gst_element_set_state(GST_ELEMENT(impl->pipeline), GST_STATE_PAUSED);
            }
        }
    }
    return request_id;
}

void AudioEngine::cancel_load(uint64_t request_id) {
    Impl* impl = impl_.get();
    if (!impl || !impl->pipeline) return;
    uint64_t current = 0;
    {
        std::lock_guard<std::mutex> lock(impl->callback_mutex);
        current = impl->load_ctx.request_id;
        if (request_id != 0 && request_id != current) return;
        impl->load_ctx.stage = Impl::LoadStage::Cancelled;
    }
    gst_element_set_state(GST_ELEMENT(impl->pipeline), GST_STATE_NULL);
    impl->queue_load_notification(current, LoadState::Cancelled, {});
}

void AudioEngine::play() {
    Impl* impl = impl_.get();
    if (!impl || !impl->pipeline) return;
    impl->set_gst_state(PlaybackState::Playing);
}

void AudioEngine::pause() {
    Impl* impl = impl_.get();
    if (!impl || !impl->pipeline) return;
    impl->set_gst_state(PlaybackState::Paused);
}

void AudioEngine::stop() {
    Impl* impl = impl_.get();
    if (!impl || !impl->pipeline) return;
    impl->set_gst_state(PlaybackState::Stopped);
}

bool AudioEngine::recover_from_error() {
    Impl* impl = impl_.get();
    if (!impl) return false;

    std::string file_to_reload;
    {
        std::lock_guard<std::mutex> lock(impl->callback_mutex);
        file_to_reload = impl->last_loaded_file;
    }

    if (file_to_reload.empty()) {
        std::cerr << "AudioEngine: No track to recover" << std::endl;
        return false;
    }

    std::cerr << "AudioEngine: Attempting error recovery for: " << file_to_reload << std::endl;

    // Destroy the current pipeline
    impl->destroy_pipeline();

    // Reset state
    impl->current_state = PlaybackState::Stopped;
    impl->audio_pad_linked = false;
    impl->seek_pending.store(false);
    impl->load_generation++;

    // Rebuild pipeline and reload the track
    if (!impl->build_pipeline(file_to_reload)) {
        std::cerr << "AudioEngine: Failed to rebuild pipeline during recovery" << std::endl;
        impl->destroy_pipeline();
        return false;
    }

    // Re-setup bus watch
    impl->remove_sources();
    GstBus* bus = gst_pipeline_get_bus(GST_PIPELINE(impl->pipeline));
    impl->bus_watch_id = gst_bus_add_watch(bus, Impl::bus_callback, this);
    gst_object_unref(bus);

    // Re-setup position timer at the same ~30fps cadence.
    impl->position_timeout_id = g_timeout_add(33, Impl::position_timeout, this);

    // Load the track again
    return load_track(file_to_reload);
}

void AudioEngine::seek(double position_seconds) {
    Impl* impl = impl_.get();
    if (!impl || !impl->pipeline) return;

    GstState state = GST_STATE_NULL;
    // Non-blocking (0 timeout): never stall the caller waiting for the
    // pipeline to finish a state change (FE-3).
    if (gst_element_get_state(GST_ELEMENT(impl->pipeline), &state,
                              nullptr, 0) == GST_STATE_CHANGE_FAILURE)
        return;
    if (state != GST_STATE_PAUSED && state != GST_STATE_PLAYING) return;

    gint64 duration_ns = 0;
    if (!gst_element_query_duration(GST_ELEMENT(impl->pipeline),
                                    GST_FORMAT_TIME, &duration_ns)) {
        return;
    }

    if (position_seconds < 0.0) position_seconds = 0.0;
    gint64 target_ns = static_cast<gint64>(position_seconds * GST_SECOND);
    if (target_ns > duration_ns) target_ns = duration_ns;
    position_seconds = static_cast<double>(target_ns) / GST_SECOND;

    // Store pending seek. Position queries report this target until the
    // pipeline confirms the flush with ASYNC_DONE, so the UI never snaps
    // back to the pre-seek position.
    ++impl->seek_generation;
    impl->pending_seek_position.store(target_ns);
    impl->seek_pending.store(true);

    GstSeekFlags flags = static_cast<GstSeekFlags>(
        GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT | GST_SEEK_FLAG_ACCURATE);
    gboolean result = gst_element_seek_simple(
        GST_ELEMENT(impl->pipeline), GST_FORMAT_TIME, flags, target_ns);
    if (!result) {
        std::cerr << "AudioEngine: Seek failed at " << position_seconds
                  << " seconds (state=" << state << ")" << std::endl;
        impl->seek_pending.store(false);
    }
}

bool AudioEngine::can_seek() const {
    Impl* impl = impl_.get();
    if (!impl || !impl->pipeline) return false;
    GstState state = GST_STATE_NULL;
    // Non-blocking cached state check; GST_CLOCK_TIME_NONE could stall
    // the GTK thread called on every position tick (FE-3).
    if (gst_element_get_state(GST_ELEMENT(impl->pipeline), &state,
                              nullptr, 0) == GST_STATE_CHANGE_FAILURE)
        return false;
    if (state != GST_STATE_PAUSED && state != GST_STATE_PLAYING) return false;
    gint64 duration_ns = 0;
    return gst_element_query_duration(GST_ELEMENT(impl->pipeline),
                                      GST_FORMAT_TIME, &duration_ns);
}

void AudioEngine::set_volume(double volume) {
    Impl* impl = impl_.get();
    if (!impl) return;
    impl->volume_ = std::clamp(volume, 0.0, 1.0);
    if (impl->volume_element) {
        // In strict bit-perfect mode, keep unity gain to avoid DSP/attenuation.
        const double applied = impl->bit_perfect_mode ? 1.0 : impl->volume_;
        g_object_set(impl->volume_element, "volume", applied, nullptr);
    }
}

double AudioEngine::get_volume() const {
    return impl_->volume_;
}

namespace {

// B137: communicate with a hard deadline.  The old bare
// g_subprocess_communicate() blocked forever if pactl/PulseAudio wedged,
// freezing whichever thread enumerated devices.
//
// The previous async/main-context implementation could hang forever after
// the timeout (default vs thread-default context mismatch) and iterating the
// global default context from a worker thread raced the GTK main loop.  Use
// the synchronous communicate call plus a watchdog thread that force-exits
// the child on timeout; force_exit closes the pipes so communicate returns
// within its 2 s budget even if the child ignores SIGTERM.
bool communicate_timeout(GSubprocess* proc, int timeout_ms, GBytes** out, GError** error) {
    std::mutex mu;
    std::condition_variable cv;
    bool finished = false;
    g_object_ref(proc);
    std::thread watchdog([&]() {
        std::unique_lock<std::mutex> lock(mu);
        if (!cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                         [&]() { return finished; })) {
            lock.unlock();
            g_subprocess_force_exit(proc);
        }
    });

    GBytes* bytes = nullptr;
    GError* err = nullptr;
    const gboolean ok = g_subprocess_communicate(proc, nullptr, nullptr,
                                                  &bytes, nullptr, &err);
    {
        std::lock_guard<std::mutex> lock(mu);
        finished = true;
    }
    cv.notify_one();
    watchdog.join();
    g_object_unref(proc);

    if (!ok) {
        if (error != nullptr) {
            *error = err;
        } else if (err != nullptr) {
            g_error_free(err);
        }
        if (bytes != nullptr) {
            g_bytes_unref(bytes);
        }
        return false;
    }
    if (out != nullptr) {
        *out = bytes;
    } else if (bytes != nullptr) {
        g_bytes_unref(bytes);
    }
    return true;
}

// Run pactl and return stdout; empty string on any failure.
std::string run_pactl(const std::vector<const char*>& args) {
    std::vector<const char*> argv = args;
    argv.push_back(nullptr);

    GSubprocessLauncher* launcher = g_subprocess_launcher_new(
        static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                      G_SUBPROCESS_FLAGS_STDERR_SILENCE));
    GError* error = nullptr;
    GSubprocess* proc =
        g_subprocess_launcher_spawnv(launcher, argv.data(), &error);
    g_object_unref(launcher);
    if (proc == nullptr) {
        if (error != nullptr) {
            g_error_free(error);
        }
        return {};
    }
    GBytes* out = nullptr;
    const bool ok = communicate_timeout(proc, 2000, &out, &error);   // B137
    g_object_unref(proc);
    if (!ok || out == nullptr) {
        if (error != nullptr) {
            g_error_free(error);
        }
        if (out != nullptr) {
            g_bytes_unref(out);
        }
        return {};
    }
    const char* data = static_cast<const char*>(g_bytes_get_data(out, nullptr));
    std::string text = data != nullptr ? data : "";
    g_bytes_unref(out);
    return text;
}

std::string trim_line(const std::string& line) {
    const size_t begin = line.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return {};
    }
    const size_t end = line.find_last_not_of(" \t\r\n");
    return line.substr(begin, end - begin + 1);
}

}  // namespace

std::string AudioEngine::get_output_device() const {
    return impl_ ? impl_->output_device : std::string{};
}

std::vector<AudioOutputDevice> AudioEngine::list_output_devices() const {
    std::vector<AudioOutputDevice> devices;

    const std::string listing = run_pactl({"pactl", "list", "sinks"});
    if (listing.empty()) {
        return devices;
    }

    bool have_current = false;
    size_t pos = 0;
    while (pos < listing.size()) {
        const size_t newline = listing.find('\n', pos);
        const std::string line =
            trim_line(listing.substr(
                pos, newline == std::string::npos ? std::string::npos
                                                  : newline - pos));
        pos = newline == std::string::npos ? listing.size() : newline + 1;

        constexpr const char* kNamePrefix = "Name: ";
        constexpr const char* kDescPrefix = "Description: ";
        if (line.rfind(kNamePrefix, 0) == 0) {
            AudioOutputDevice device;
            device.name = trim_line(line.substr(std::strlen(kNamePrefix)));
            device.description = device.name;
            devices.push_back(std::move(device));
            have_current = true;
        } else if (have_current && !devices.empty() &&
                   line.rfind(kDescPrefix, 0) == 0) {
            devices.back().description =
                trim_line(line.substr(std::strlen(kDescPrefix)));
        }
    }

    std::string default_sink = trim_line(run_pactl({"pactl", "get-default-sink"}));
    for (auto& device : devices) {
        device.is_default = !default_sink.empty() &&
                            device.name == default_sink;
    }
    return devices;
}

void AudioEngine::set_output_device(const std::string& sink_name) {
    Impl* impl = impl_.get();
    if (!impl) return;

    impl->output_device = sink_name;
    if (impl->autoaudiosink == nullptr ||
        g_object_class_find_property(G_OBJECT_GET_CLASS(impl->autoaudiosink),
                                     "device") == nullptr) {
        // No live element to retarget; build_pipeline() applies
        // impl->output_device to the next pipeline.
        return;
    }

    std::string target = sink_name;
    if (target.empty()) {
        // pulsesink ignores a NULL device on a live stream (verified:
        // setting NULL does not move an open stream), so resolve the
        // current default sink and name it explicitly.
        target = trim_line(run_pactl({"pactl", "get-default-sink"}));
        if (target.empty()) {
            // Leave the live stream where it is; new pipelines still
            // get the system default (no "device" set at build time).
            return;
        }
    }

    // pulsesink reopens its stream with the new device when the property
    // changes on a live pipeline (verified on PipeWire): instant switch
    // with no pipeline rebuild, no UI-thread stall, position preserved.
    g_object_set(impl->autoaudiosink, "device", target.c_str(), nullptr);
}

void AudioEngine::set_gapless_enabled(bool enabled) {
    Impl* impl = impl_.get();
    if (!impl) return;
    impl->gapless_enabled = enabled;
    if (!enabled) {
        std::lock_guard<std::mutex> lock(impl->next_track_mutex);
        impl->clear_next_track();
    }
}

bool AudioEngine::is_gapless_enabled() const {
    Impl* impl = impl_.get();
    if (!impl) return false;
    return impl->gapless_enabled;
}

void AudioEngine::preload_next_track(const MediaSource& source) {
    Impl* impl = impl_.get();
    if (!impl || !impl->gapless_enabled) {
        clear_preloaded_next_track();
        return;
    }
    // Gapless handoff is currently implemented only for local-file pipelines.
    // CachedStream/appsrc handoff is not safe to commit yet, so do not preload.
    if (source.transport != MediaTransport::LocalFile || source.uri.empty()) {
        clear_preloaded_next_track();
        return;
    }
    std::lock_guard<std::mutex> lock(impl->next_track_mutex);
    impl->clear_next_track();
    // Only mark the path as preloaded; actual gapless swap is handled by the
    // existing local-track pipeline path (not CachedStream/appsrc).
    impl->next_file_path = source.uri;
    impl->next_track_ready.store(false);
}

void AudioEngine::clear_preloaded_next_track() {
    Impl* impl = impl_.get();
    if (!impl) return;
    std::lock_guard<std::mutex> lock(impl->next_track_mutex);
    impl->clear_next_track();
}

bool AudioEngine::commit_next_track() {
    Impl* impl = impl_.get();
    if (!impl || !impl->gapless_enabled) return false;
    // CachedStream/appsrc gapless handoff is not implemented safely; only the
    // legacy local-track swap path (when prebuilt next decodebin is ready)
    // may commit.
    std::lock_guard<std::mutex> lock(impl->next_track_mutex);
    if (!impl->next_track_ready.load() || !impl->next_decodebin) return false;
    // No appsrc/cloud-source handoff here.
    return false;
}

bool AudioEngine::has_preloaded_next() const {
    Impl* impl = impl_.get();
    if (!impl) return false;
    std::lock_guard<std::mutex> lock(impl->next_track_mutex);
    return impl->next_track_ready.load() && impl->next_decodebin != nullptr;
}

int AudioEngine::get_source_sample_rate() const {
    Impl* impl = impl_.get();
    if (!impl) return 0;
    std::lock_guard<std::mutex> lock(impl->callback_mutex);
    return impl->source_sample_rate;
}

int AudioEngine::get_source_channels() const {
    Impl* impl = impl_.get();
    if (!impl) return 0;
    std::lock_guard<std::mutex> lock(impl->callback_mutex);
    return impl->source_channels;
}

std::string AudioEngine::get_source_format() const {
    Impl* impl = impl_.get();
    if (!impl) return {};
    std::lock_guard<std::mutex> lock(impl->callback_mutex);
    return impl->source_format;
}

int AudioEngine::get_output_sample_rate() const {
    Impl* impl = impl_.get();
    if (!impl || !impl->pipeline) return 0;
    // Query the audio sink's negotiated caps for the actual output format.
    GstPad* pad = gst_element_get_static_pad(impl->autoaudiosink, "sink");
    if (!pad) pad = gst_element_get_static_pad(impl->volume_element, "sink");
    if (!pad) return 0;
    GstCaps* caps = gst_pad_get_current_caps(pad);
    gst_object_unref(pad);
    if (!caps) return 0;
    GstStructure* s = gst_caps_get_structure(caps, 0);
    int rate = 0;
    if (s) gst_structure_get_int(s, "rate", &rate);
    gst_caps_unref(caps);
    return rate;
}

int AudioEngine::get_output_channels() const {
    Impl* impl = impl_.get();
    if (!impl || !impl->pipeline) return 0;
    GstPad* pad = gst_element_get_static_pad(impl->autoaudiosink, "sink");
    if (!pad) pad = gst_element_get_static_pad(impl->volume_element, "sink");
    if (!pad) return 0;
    GstCaps* caps = gst_pad_get_current_caps(pad);
    gst_object_unref(pad);
    if (!caps) return 0;
    GstStructure* s = gst_caps_get_structure(caps, 0);
    int ch = 0;
    if (s) gst_structure_get_int(s, "channels", &ch);
    gst_caps_unref(caps);
    return ch;
}

std::string AudioEngine::get_output_format() const {
    Impl* impl = impl_.get();
    if (!impl || !impl->pipeline) return {};
    GstPad* pad = gst_element_get_static_pad(impl->autoaudiosink, "sink");
    if (!pad) pad = gst_element_get_static_pad(impl->volume_element, "sink");
    if (!pad) return {};
    GstCaps* caps = gst_pad_get_current_caps(pad);
    gst_object_unref(pad);
    if (!caps) return {};
    GstStructure* s = gst_caps_get_structure(caps, 0);
    std::string fmt;
    if (s) {
        const gchar* f = gst_structure_get_string(s, "format");
        if (f && *f) {
            fmt = f;
        } else {
            const gchar* name = gst_structure_get_name(s);
            fmt = name ? name : "";
        }
    }
    gst_caps_unref(caps);
    return fmt;
}

void AudioEngine::set_bit_perfect_mode(bool enabled) {
    Impl* impl = impl_.get();
    if (!impl) return;
    std::lock_guard<std::mutex> lock(impl->callback_mutex);
    impl->bit_perfect_mode = enabled;
    if (impl->volume_element) {
        // Bit-perfect uses unity gain so PCM is untouched; otherwise restore
        // the user's stored volume immediately.
        g_object_set(impl->volume_element, "volume",
                     enabled ? 1.0 : impl->volume_, nullptr);
    }
}

bool AudioEngine::is_bit_perfect_mode() const {
    Impl* impl = impl_.get();
    if (!impl) return false;
    std::lock_guard<std::mutex> lock(impl->callback_mutex);
    return impl->bit_perfect_mode;
}

bool AudioEngine::is_bit_perfect_verified() const {
    Impl* impl = impl_.get();
    if (!impl) return false;
    std::lock_guard<std::mutex> lock(impl->callback_mutex);
    if (!impl->bit_perfect_mode) return false;
    if (!impl->pipeline) return false;
    // Verify only when we know both source and output negotiated caps and they
    // match exactly (no resampling / format conversion visible at sink caps).
    const int src_rate = impl->source_sample_rate;
    const int src_ch = impl->source_channels;
    const std::string src_fmt = impl->source_format;
    if (src_rate <= 0 || src_ch <= 0 || src_fmt.empty()) return false;

    GstPad* pad = gst_element_get_static_pad(impl->autoaudiosink, "sink");
    if (!pad) pad = gst_element_get_static_pad(impl->volume_element, "sink");
    if (!pad) return false;
    GstCaps* caps = gst_pad_get_current_caps(pad);
    gst_object_unref(pad);
    if (!caps) return false;
    GstStructure* s = gst_caps_get_structure(caps, 0);
    int out_rate = 0, out_ch = 0;
    std::string out_fmt;
    if (s) {
        gst_structure_get_int(s, "rate", &out_rate);
        gst_structure_get_int(s, "channels", &out_ch);
        const gchar* f = gst_structure_get_string(s, "format");
        if (f && *f) out_fmt = f;
    }
    gst_caps_unref(caps);
    if (out_rate <= 0 || out_ch <= 0 || out_fmt.empty()) return false;
    return src_rate == out_rate && src_ch == out_ch && src_fmt == out_fmt;
}

// ---------------------------------------------------------------------------
// State queries
// ---------------------------------------------------------------------------

AudioEngine::PlaybackState AudioEngine::get_state() const {
    std::lock_guard<std::mutex> lock(impl_->callback_mutex);
    return impl_->current_state;
}

std::optional<double> AudioEngine::get_position() const {
    Impl* impl = impl_.get();
    if (!impl || !impl->pipeline) return std::nullopt;

    gint64 pos = 0;
    if (!gst_element_query_position(GST_ELEMENT(impl->pipeline),
                                    GST_FORMAT_TIME, &pos)) {
        return std::nullopt;
    }
    return static_cast<double>(pos) / GST_SECOND;
}

std::optional<double> AudioEngine::get_duration() const {
    Impl* impl = impl_.get();
    if (!impl || !impl->pipeline) return std::nullopt;

    gint64 dur = 0;
    if (!gst_element_query_duration(GST_ELEMENT(impl->pipeline),
                                    GST_FORMAT_TIME, &dur)) {
        return std::nullopt;
    }
    return static_cast<double>(dur) / GST_SECOND;
}

double AudioEngine::get_viz_sample_rate() const {
    Impl* impl = impl_.get();
    if (!impl || !impl->pipeline) return 44100.0;

    // Query the caps on the appsink's sink pad to get the actual negotiated rate.
    if (impl->appsink) {
        GstPad* sink_pad = gst_element_get_static_pad(impl->appsink, "sink");
        if (sink_pad) {
            GstCaps* caps = gst_pad_get_current_caps(sink_pad);
            if (!caps) {
                caps = gst_pad_query_caps(sink_pad, nullptr);
            }
            if (caps) {
                GstStructure* s = gst_caps_get_structure(caps, 0);
                if (s) {
                    gint rate = 0;
                    if (gst_structure_get_int(s, "rate", &rate) && rate > 0) {
                        gst_caps_unref(caps);
                        gst_object_unref(sink_pad);
                        return static_cast<double>(rate);
                    }
                }
                gst_caps_unref(caps);
            }
            gst_object_unref(sink_pad);
        }
    }
    // Fallback to the configured capsfilter rate.
    return 44100.0;
}

// ---------------------------------------------------------------------------
// Callbacks
// ---------------------------------------------------------------------------

void AudioEngine::set_position_callback(PositionCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->callback_mutex);
    impl_->position_cb = std::move(cb);
}

void AudioEngine::set_state_callback(StateCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->callback_mutex);
    impl_->state_cb = std::move(cb);
}

void AudioEngine::set_eos_callback(EndOfStreamCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->callback_mutex);
    impl_->eos_cb = std::move(cb);
}

void AudioEngine::set_error_callback(ErrorCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->callback_mutex);
    impl_->error_cb = std::move(cb);
}

void AudioEngine::set_track_swapped_callback(TrackSwappedCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->callback_mutex);
    impl_->track_swapped_cb = std::move(cb);
}

void AudioEngine::set_load_state_callback(LoadStateCallback cb) {
    {
        std::lock_guard<std::mutex> lock(impl_->callback_mutex);
        impl_->load_state_cb = cb;
    }
    std::lock_guard<std::mutex> lock(impl_->load_cb_state->mutex);
    impl_->load_cb_state->cb = std::move(cb);
}

void AudioEngine::set_buffering_progress_callback(BufferingProgressCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->callback_mutex);
    impl_->buffering_progress_cb = std::move(cb);
}

void AudioEngine::set_ram_cache(RemoteMediaRamCache* cache) {
    impl_->ram_cache_ = cache;
}

void AudioEngine::set_disk_cache(RemoteMediaCache* cache) {
    impl_->disk_cache_ = cache;
}

void AudioEngine::set_transport(RemoteMediaTransport* transport) {
    impl_->transport_ = transport;
}

void AudioEngine::set_viz_samples_callback(VizSamplesCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->viz_state->mutex);
    impl_->viz_state->cb = std::move(cb);
}

// ---------------------------------------------------------------------------
// Internal implementation
// ---------------------------------------------------------------------------

gboolean AudioEngine::Impl::bus_callback(GstBus* bus, GstMessage* msg,
                                         gpointer user_data) {
    (void)bus;
    AudioEngine* self = static_cast<AudioEngine*>(user_data);
    self->impl_->handle_message(msg);
    return TRUE;
}

void AudioEngine::Impl::handle_message(GstMessage* msg) {
    switch (GST_MESSAGE_TYPE(msg)) {
        case GST_MESSAGE_STATE_CHANGED: {
            if (GST_MESSAGE_SRC(msg) == GST_OBJECT(pipeline)) {
                GstState old_state, new_state, pending_state;
                gst_message_parse_state_changed(msg, &old_state, &new_state,
                                                &pending_state);
                // [NEW] Async load stage: NULL reached -> preroll.
                {
                    LoadContext ctx;
                    {
                        std::lock_guard<std::mutex> lock(callback_mutex);
                        ctx = load_ctx;
                    }
                    if (ctx.stage == LoadStage::WaitingForNull &&
                        (new_state == GST_STATE_NULL || new_state == GST_STATE_READY) &&
                        ctx.request_id == load_generation.load()) {
                        apply_source_location(ctx.source);
                        audio_pad_linked = false;
                        {
                            std::lock_guard<std::mutex> lock(callback_mutex);
                            if (load_ctx.request_id == ctx.request_id) {
                                load_ctx.stage = LoadStage::Prerolling;
                            }
                        }
                        gst_element_set_state(GST_ELEMENT(pipeline), GST_STATE_PAUSED);
                    } else if (ctx.stage == LoadStage::Ready &&
                               new_state == GST_STATE_PLAYING &&
                               ctx.request_id == load_generation.load()) {
                        emit_load_state(ctx.request_id, LoadState::Playing, {});
                    }
                }

                PlaybackState new_playback_state = PlaybackState::Stopped;
                switch (new_state) {
                    case GST_STATE_PLAYING:
                        new_playback_state = PlaybackState::Playing;
                        break;
                    case GST_STATE_PAUSED:
                        new_playback_state = PlaybackState::Paused;
                        break;
                    case GST_STATE_READY:
                    case GST_STATE_NULL:
                        new_playback_state = PlaybackState::Stopped;
                        break;
                    default:
                        break;
                }

                StateCallback cb;
                PlaybackState emitted_state = PlaybackState::Stopped;
                bool emit = false;
                {
                    std::lock_guard<std::mutex> lock(callback_mutex);
                    if (new_playback_state != current_state) {
                        current_state = new_playback_state;
                        emitted_state = current_state;
                        cb = state_cb;
                        emit = true;
                    }
                }
                if (emit && cb) cb(emitted_state);
            }
            break;
        }
        case GST_MESSAGE_ASYNC_DONE: {
            // [NEW] Preroll completion for the async load path.
            {
                LoadContext ctx;
                {
                    std::lock_guard<std::mutex> lock(callback_mutex);
                    ctx = load_ctx;
                }
                if (ctx.stage == LoadStage::Prerolling &&
                    ctx.request_id == load_generation.load()) {
                    bool ok = audio_pad_linked;
                    {
                        std::lock_guard<std::mutex> lock(callback_mutex);
                        if (load_ctx.request_id == ctx.request_id) {
                            load_ctx.stage = ok ? LoadStage::Ready : LoadStage::Failed;
                        }
                        if (ok && ctx.source.transport == MediaTransport::LocalFile)
                            last_loaded_file = ctx.source.uri;
                    }
                    if (ok) {
                        emit_load_state(ctx.request_id, LoadState::Ready, {});
                    } else if (ctx.options.expected_duration.has_value()) {
                        // No pad yet but caller supplied a duration: still
                        // report ready; decodebin may link moments later.
                        std::lock_guard<std::mutex> lock(callback_mutex);
                        load_ctx.stage = LoadStage::Ready;
                        emit_load_state(ctx.request_id, LoadState::Ready, {});
                    } else {
                        emit_load_state(ctx.request_id, LoadState::Failed,
                                        "no audio stream");
                    }
                }
            }
            // Only emit position if this is the current load generation
            double pos = 0.0, dur = 0.0;
            {
                gint64 pos_ns = 0, dur_ns = 0;
                if (gst_element_query_position(
                        GST_ELEMENT(pipeline), GST_FORMAT_TIME, &pos_ns)) {
                    pos = static_cast<double>(pos_ns) / GST_SECOND;
                }
                if (gst_element_query_duration(
                        GST_ELEMENT(pipeline), GST_FORMAT_TIME, &dur_ns)) {
                    dur = static_cast<double>(dur_ns) / GST_SECOND;
                }
            }
            PositionCallback cb;
            {
                std::lock_guard<std::mutex> lock(callback_mutex);
                cb = position_cb;
            }
            if (cb) cb(pos, dur);

            // If a seek was pending, clear the pending flag
            if (seek_pending.load()) {
                seek_pending.store(false);
            }
            break;
        }
        case GST_MESSAGE_DURATION_CHANGED: {
            double pos = 0.0, dur = 0.0;
            {
                gint64 pos_ns = 0, dur_ns = 0;
                if (gst_element_query_position(
                        GST_ELEMENT(pipeline), GST_FORMAT_TIME, &pos_ns)) {
                    pos = static_cast<double>(pos_ns) / GST_SECOND;
                }
                if (gst_element_query_duration(
                        GST_ELEMENT(pipeline), GST_FORMAT_TIME, &dur_ns)) {
                    dur = static_cast<double>(dur_ns) / GST_SECOND;
                }
            }
            PositionCallback cb;
            {
                std::lock_guard<std::mutex> lock(callback_mutex);
                cb = position_cb;
            }
            if (cb) cb(pos, dur);
            break;
        }
        case GST_MESSAGE_EOS: {
            EndOfStreamCallback cb;
            {
                std::lock_guard<std::mutex> lock(callback_mutex);
                cb = eos_cb;
            }
            if (cb) cb();
            break;
        }
        case GST_MESSAGE_ERROR: {
            GError* err = nullptr;
            gchar* debug = nullptr;
            gst_message_parse_error(msg, &err, &debug);
            std::string error = err ? err->message : "Unknown error";
            if (debug) error += " (" + std::string(debug) + ")";
            if (err) g_error_free(err);
            g_free(debug);
            {
                std::lock_guard<std::mutex> lock(callback_mutex);
                current_state = PlaybackState::Error;
            }
            ErrorCallback error_cb_copy;
            StateCallback state_cb_copy;
            uint64_t failed_request = 0;
            {
                std::lock_guard<std::mutex> lock(callback_mutex);
                error_cb_copy = error_cb;
                state_cb_copy = state_cb;
                if (load_ctx.stage == LoadStage::WaitingForNull ||
                    load_ctx.stage == LoadStage::Prerolling ||
                    load_ctx.stage == LoadStage::Ready) {
                    failed_request = load_ctx.request_id;
                    load_ctx.stage = LoadStage::Failed;
                }
            }
            if (failed_request != 0) {
                emit_load_state(failed_request, LoadState::Failed, error);
            }
            if (error_cb_copy) error_cb_copy(error);
            if (state_cb_copy)
                state_cb_copy(PlaybackState::Error);
            break;
        }
        case GST_MESSAGE_BUFFERING: {
            gint percent = 0;
            gst_message_parse_buffering(msg, &percent);
            {
                std::function<void(int)> progress_cb;
                {
                    std::lock_guard<std::mutex> lock(callback_mutex);
                    progress_cb = buffering_progress_cb;
                }
                if (progress_cb) progress_cb(percent);
            }
            StateCallback cb;
            PlaybackState emitted_state = PlaybackState::Stopped;
            bool emit = false;
            {
                std::lock_guard<std::mutex> lock(callback_mutex);
                if (percent < 100) {
                    if (!buffering) {
                        buffering = true;
                        state_before_buffering = current_state;
                    }
                    current_state = PlaybackState::Buffering;
                    emitted_state = current_state;
                    cb = state_cb;
                    emit = true;
                } else {
                    buffering = false;
                    current_state = state_before_buffering;
                    emitted_state = current_state;
                    cb = state_cb;
                    emit = true;
                }
            }
            if (emit && cb) cb(emitted_state);
            break;
        }
        default:
            break;
    }
}

gboolean AudioEngine::Impl::position_timeout(gpointer user_data) {
    AudioEngine* self = static_cast<AudioEngine*>(user_data);
    self->impl_->update_position();
    return G_SOURCE_CONTINUE;
}

void AudioEngine::Impl::update_position() {
    if (track_swapped_pending.exchange(false)) {
        std::string path;
        std::function<void(const std::string&)> cb;
        {
            std::lock_guard<std::mutex> lock(next_track_mutex);
            path = swapped_file_path;
            swapped_file_path.clear();
        }
        {
            std::lock_guard<std::mutex> lock(callback_mutex);
            cb = track_swapped_cb;
        }
        if (cb && !path.empty()) cb(path);
    }
    gint64 pos_ns = 0, dur_ns = 0;
    bool have_pos = pipeline &&
        gst_element_query_position(GST_ELEMENT(pipeline), GST_FORMAT_TIME,
                                   &pos_ns);
    bool have_dur = pipeline &&
        gst_element_query_duration(GST_ELEMENT(pipeline), GST_FORMAT_TIME,
                                   &dur_ns);

    double duration =
        have_dur ? static_cast<double>(dur_ns) / GST_SECOND : 0.0;

    double position;
    if (seek_pending.load(std::memory_order_acquire)) {
        // A flush seek is in flight; report the requested target instead of
        // the stale pre-seek pipeline position. Acquire synchronizes with the
        // stores in AudioEngine::seek().
        position = static_cast<double>(
            pending_seek_position.load(std::memory_order_acquire)) / GST_SECOND;
    } else {
        position =
            have_pos ? static_cast<double>(pos_ns) / GST_SECOND : 0.0;
    }

    PositionCallback cb;
    {
        std::lock_guard<std::mutex> lock(callback_mutex);
        cb = position_cb;
    }
    if (cb) cb(position, duration);
}

} // namespace lollypop