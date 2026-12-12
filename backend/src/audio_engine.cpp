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
#include <gio/gio.h>
#include <glib.h>
#include <unistd.h>
#include <iostream>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <optional>
#include <vector>
#include <atomic>

namespace lollypop {

struct AudioEngine::Impl {
    GstElement* pipeline = nullptr;
    GstElement* filesrc = nullptr;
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
    void destroy_pipeline();
    static void on_decodebin_pad_added(GstElement* decodebin, GstPad* pad,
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
    }
    {
        std::lock_guard<std::mutex> viz_lock(impl->viz_state->mutex);
        impl->viz_state->cb = nullptr;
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

bool AudioEngine::Impl::build_pipeline(const std::string& uri) {
    // Create the top-level pipeline bin first: every element below is added
    // to it. Without this the add/link calls operate on a null bin.
    pipeline = gst_pipeline_new("lollypop-pipeline");
    if (!pipeline) {
        std::cerr << "AudioEngine: Failed to create pipeline" << std::endl;
        return false;
    }

    // filesrc
    filesrc = gst_element_factory_make("filesrc", "filesrc");
    if (!filesrc) {
        std::cerr << "AudioEngine: Failed to create filesrc" << std::endl;
        return false;
    }
    g_object_set(filesrc, "location", uri.c_str(), nullptr);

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
    gst_bin_add_many(GST_BIN(pipeline),
                     filesrc, decodebin, audioconvert, audioresample, tee,
                     viz_queue, viz_audioconvert, viz_audioresample,
                     viz_capsfilter, appsink, audio_queue, volume_element,
                     autoaudiosink, nullptr);

    // Link the static chain: filesrc -> decodebin -> audioconvert ->
    // audioresample -> tee
    // Note: decodebin's source pads are added dynamically, so we link
    // filesrc -> decodebin now, and decodebin -> audioconvert via
    // the pad-added signal.
    if (!gst_element_link(filesrc, decodebin)) {
        std::cerr << "AudioEngine: Failed to link filesrc to decodebin"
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

    // Clear gapless state
    next_file_path.clear();
    next_track_ready.store(false);
    next_decodebin = nullptr;
    next_filesrc = nullptr;
    next_decodebin_pad = nullptr;
    next_audio_pad_linked = false;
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
    // Safe redesign: the custom filesrc/decodebin pipeline does not expose a
    // supported about-to-finish signal, and prerolling a second decodebin into
    // the same live pipeline proved unstable (not-linked stream errors).
    // Gapless requires a pipeline architecture that natively supports it
    // (e.g. playbin3/uridecodebin3 with about-to-finish). Keep inert for now.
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
        g_object_set(impl->volume_element, "volume", impl->volume_,
                     nullptr);
    }
}

double AudioEngine::get_volume() const {
    return impl_->volume_;
}

namespace {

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
    const bool ok = g_subprocess_communicate(proc, nullptr, nullptr, &out,
                                             nullptr, &error);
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
    const auto apply_to_element = [impl, &sink_name]() {
        if (impl->autoaudiosink != nullptr &&
            g_object_class_find_property(
                G_OBJECT_GET_CLASS(impl->autoaudiosink), "device") != nullptr) {
            g_object_set(impl->autoaudiosink, "device",
                         sink_name.empty() ? nullptr : sink_name.c_str(),
                         nullptr);
        }
    };
    apply_to_element();

    // pulsesink only opens its stream with the device set at pipeline
    // build time, so a mid-track switch rebuilds the pipeline at the
    // same position/state (same path as error recovery).
    if (!impl->pipeline || impl->last_loaded_file.empty() ||
        impl->current_state == PlaybackState::Stopped) {
        return;
    }

    const bool was_playing = impl->current_state == PlaybackState::Playing;
    double position = 0.0;
    if (const auto current = get_position()) {
        position = *current;
    }
    const std::string file = impl->last_loaded_file;

    impl->destroy_pipeline();
    impl->current_state = PlaybackState::Stopped;
    impl->audio_pad_linked = false;
    impl->seek_pending.store(false);
    impl->load_generation++;

    if (!impl->build_pipeline(file)) {
        impl->destroy_pipeline();
        return;
    }
    impl->remove_sources();
    GstBus* bus = gst_pipeline_get_bus(GST_PIPELINE(impl->pipeline));
    impl->bus_watch_id = gst_bus_add_watch(bus, Impl::bus_callback, this);
    gst_object_unref(bus);
    impl->position_timeout_id =
        g_timeout_add(33, Impl::position_timeout, this);

    if (!load_track(file)) {
        return;
    }
    if (position > 0.5) {
        seek(position);
    }
    if (was_playing) {
        play();
    }
}

void AudioEngine::set_gapless_enabled(bool enabled) {
    Impl* impl = impl_.get();
    if (!impl) return;
    impl->gapless_enabled = enabled;
    if (!enabled) {
        impl->clear_next_track();
    }
}

bool AudioEngine::is_gapless_enabled() const {
    Impl* impl = impl_.get();
    if (!impl) return false;
    return impl->gapless_enabled;
}

void AudioEngine::preload_next_track(const std::string& /*file_path*/) {
    // Intentionally disabled: safe gapless is not supported by the current
    // custom decodebin pipeline (no about-to-finish; second-decodebin preroll
    // was unstable). Keep as no-op to avoid regressions.
    clear_preloaded_next_track();
}

void AudioEngine::clear_preloaded_next_track() {
    Impl* impl = impl_.get();
    if (!impl) return;
    std::lock_guard<std::mutex> lock(impl->next_track_mutex);
    impl->clear_next_track();
}

void AudioEngine::commit_next_track() {
    Impl* impl = impl_.get();
    if (!impl) return;
    // This is just a no-op for API consistency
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
            {
                std::lock_guard<std::mutex> lock(callback_mutex);
                error_cb_copy = error_cb;
                state_cb_copy = state_cb;
            }
            if (error_cb_copy) error_cb_copy(error);
            if (state_cb_copy)
                state_cb_copy(PlaybackState::Error);
            break;
        }
        case GST_MESSAGE_BUFFERING: {
            gint percent = 0;
            gst_message_parse_buffering(msg, &percent);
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