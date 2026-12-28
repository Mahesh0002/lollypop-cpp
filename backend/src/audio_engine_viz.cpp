#include "audio_engine_impl.hpp"

#include <cstddef>
#include <functional>
#include <iostream>
#include <mutex>
#include <vector>

namespace lollypop {

void AudioEngine::Impl::configure_viz_appsink() {
    auto& impl = *this;
    // Configure the visualization queue to drop buffers when the visualizer
    // lags.
    g_object_set(impl.viz_queue, "leaky", 2, nullptr);

    // Configure appsink: pull-based, emit signals, single buffered, drop.
    g_object_set(impl.appsink, "emit-signals", TRUE, nullptr);
    g_object_set(impl.appsink, "max-buffers", 1, nullptr);
    g_object_set(impl.appsink, "drop", TRUE, nullptr);
    g_object_set(impl.appsink, "sync", FALSE, nullptr);
    g_object_set(impl.appsink, "async", FALSE, nullptr);
    // Feed the visualizer from the appsink branch. The handler runs on the
    // streaming thread, converts interleaved S16 stereo to mono float, then
    // hands the samples to VisualizerEngine (via set_viz_samples_callback).
    // The handler receives closure-owned data, not Impl, so a streaming
    // callback can never touch a destroyed AudioEngine.
    impl.viz_signal_data = new VizSignalData{impl.viz_state};
    g_signal_connect_data(impl.appsink, "new-sample",
                          G_CALLBACK(on_viz_sample),
                          impl.viz_signal_data,
                          [](gpointer data, GClosure*) {
                              delete static_cast<VizSignalData*>(data);
                          },
                          GConnectFlags(0));
}

bool AudioEngine::Impl::configure_viz_caps() {
    auto& impl = *this;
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
    g_object_set(impl.viz_capsfilter, "caps", caps, nullptr);
    gst_caps_unref(caps);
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

} // namespace lollypop
