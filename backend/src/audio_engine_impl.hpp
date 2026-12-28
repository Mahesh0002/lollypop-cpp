#pragma once

#include "audio_engine.hpp"

#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <glib.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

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

    // Internal shard helpers (no extra state ownership).
    void reset_cloud_source_for_load(const MediaSource& source);
    void configure_viz_appsink();
    bool configure_viz_caps();
};

} // namespace lollypop
