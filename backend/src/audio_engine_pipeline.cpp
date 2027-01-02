#include "audio_engine_impl.hpp"

#include <gst/app/gstappsrc.h>

#include <iostream>
#include <mutex>
#include <string>

namespace lollypop {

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
        // No caps set - decodebin will autodetect from FLAC data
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

    // A headless environment (CI, container, no audio daemon) can create
    // pulsesink successfully yet fail when it reaches READY. Probe the sink
    // and fall back through autoaudiosink to fakesink so decoding and async
    // load-state callbacks still work without an audio server.
    const auto sink_can_reach_ready = [](GstElement* element) {
        if (!element) return false;
        const GstStateChangeReturn result =
            gst_element_set_state(element, GST_STATE_READY);
        gst_element_set_state(element, GST_STATE_NULL);
        return result != GST_STATE_CHANGE_FAILURE;
    };
    if (!sink_can_reach_ready(autoaudiosink)) {
        if (autoaudiosink) {
            gst_element_set_state(autoaudiosink, GST_STATE_NULL);
            gst_object_unref(autoaudiosink);
        }
        autoaudiosink = gst_element_factory_make("autoaudiosink", "audio-output");
        if (!sink_can_reach_ready(autoaudiosink)) {
            if (autoaudiosink) {
                gst_element_set_state(autoaudiosink, GST_STATE_NULL);
                gst_object_unref(autoaudiosink);
            }
            autoaudiosink = gst_element_factory_make("fakesink", "audio-output");
        }
    }

    // Route to the requested sink (system default when empty). Only
    // elements exposing a "device" property (pulsesink) accept this.
    if (autoaudiosink && !output_device.empty() &&
        g_object_class_find_property(G_OBJECT_GET_CLASS(autoaudiosink),
                                     "device") != nullptr) {
        g_object_set(autoaudiosink, "device", output_device.c_str(),
                     nullptr);
    }

    // Validate all elements. CachedStream uses appsrc (filesrc is null), so
    // check the transport's actual source element instead of requiring both.
    const bool has_source =
        (current_transport == MediaTransport::CachedStream) ? (appsrc != nullptr)
                                                            : (filesrc != nullptr);
    if (!has_source || !decodebin || !audioconvert || !audioresample || !tee ||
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

    // Configure visualization queue, appsink, and viz_signal_data hookup.
    configure_viz_appsink();

    // Set the post-tee volume to the initial level.
    g_object_set(volume_element, "volume", volume_, nullptr);

    // Negotiate visualization caps.
    if (!configure_viz_caps()) {
        return false;
    }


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

    if (appsrc) {
        g_signal_handlers_disconnect_by_data(appsrc, this);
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

} // namespace lollypop
