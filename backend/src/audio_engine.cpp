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

#include "audio_engine_impl.hpp"

#include <unistd.h>

#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>

namespace lollypop {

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

    // Disconnect appsrc callbacks before the pipeline goes away; need-data /
    // seek-data carry Impl* as user data and can race pipeline teardown.
    if (impl->appsrc) {
        g_signal_handlers_disconnect_by_data(impl->appsrc, impl);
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

// ---------------------------------------------------------------------------
// Playback control
// ---------------------------------------------------------------------------

uint64_t AudioEngine::load_track(const std::string& file_path) {
    if (file_path.empty()) {
        std::cerr << "AudioEngine: Empty file path" << std::endl;
        return 0;
    }

    if (access(file_path.c_str(), F_OK) != 0) {
        std::cerr << "AudioEngine: File does not exist: " << file_path
                  << std::endl;
        return 0;
    }

    MediaSource source;
    source.transport = MediaTransport::LocalFile;
    source.uri = file_path;
    LoadOptions options;
    // load_generation will be assigned inside load_source()
    return load_source(source, options);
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
        impl->reset_cloud_source_for_load(source);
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
    return load_track(file_to_reload) != 0;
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
