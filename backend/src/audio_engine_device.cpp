#include "audio_engine_impl.hpp"

#include <gio/gio.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace lollypop {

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

} // namespace lollypop
