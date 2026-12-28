#include "audio_engine_impl.hpp"

#include <mutex>
#include <string>

namespace lollypop {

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

} // namespace lollypop
