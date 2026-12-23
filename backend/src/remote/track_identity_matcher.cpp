#include "remote/track_identity_matcher.hpp"
#include "remote/remote_util.hpp"
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
namespace lollypop {
namespace {
uint32_t be32(const unsigned char* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}
std::string hex_of(const unsigned char* p, size_t n) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        out += digits[p[i] >> 4];
        out += digits[p[i] & 0xF];
    }
    return out;
}
bool all_zero(const unsigned char* p, size_t n) {
    for (size_t i = 0; i < n; ++i) if (p[i] != 0) return false;
    return true;
}
std::string lower_str(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
}  // namespace
std::optional<FlacStreamInfo> TrackIdentityMatcher::read_streaminfo(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    unsigned char header[4];
    if (!in.read(reinterpret_cast<char*>(header), 4)) return std::nullopt;
    if (std::memcmp(header, "fLaC", 4) != 0) return std::nullopt;
    bool last = false;
    while (!last && in) {
        unsigned char block_header[4];
        if (!in.read(reinterpret_cast<char*>(block_header), 4)) return std::nullopt;
        unsigned type = block_header[0] & 0x7F;
        last = (block_header[0] & 0x80) != 0;
        uint32_t length = (static_cast<uint32_t>(block_header[1]) << 16) |
                          (static_cast<uint32_t>(block_header[2]) << 8) | block_header[3];
        if (type == 0) {  // STREAMINFO, 34 bytes
            std::array<unsigned char, 34> info{};
            if (!in.read(reinterpret_cast<char*>(info.data()), 34)) return std::nullopt;
            FlacStreamInfo out;
            // Bytes 10..27: 20 bits sample rate, 3 bits/ch-1, 5 bits bps-1,
            // 36 bits total samples (big-endian bit packing).
            uint64_t packed = 0;
            for (int i = 0; i < 8; ++i) packed = (packed << 8) | info[10 + i];
            out.sample_rate = static_cast<int>((packed >> 44) & 0xFFFFF);
            out.channels = static_cast<int>(((packed >> 41) & 0x7) + 1);
            out.bit_depth = static_cast<int>(((packed >> 36) & 0x1F) + 1);
            out.total_samples = packed & 0xFFFFFFFFFULL;
            if (!all_zero(info.data() + 18, 16)) out.audio_md5 = hex_of(info.data() + 18, 16);
            return out;
        }
        in.seekg(static_cast<std::streamoff>(length), std::ios::cur);
    }
    return std::nullopt;
}
std::string TrackIdentityMatcher::decoded_audio_md5(const std::string& path) {
    if (!gst_is_initialized()) gst_init(nullptr, nullptr);
    // Escape backslashes and double-quotes so the path cannot break the
    // gst_parse_launch element-description string.
    std::string safe_path;
    safe_path.reserve(path.size() + 2);
    for (char c : path) {
        if (c == '\\' || c == '"') safe_path += '\\';
        safe_path += c;
    }
    GstElement* pipeline = gst_parse_launch(
        ("filesrc location=\"" + safe_path + "\" ! decodebin ! audioconvert ! appsink name=sink").c_str(),
        nullptr);
    if (!pipeline) return {};
    GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline), "sink");
    if (!sink) { gst_object_unref(pipeline); return {}; }
    g_object_set(sink, "emit-signals", FALSE, "sync", FALSE, nullptr);
    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        gst_object_unref(sink);
        gst_object_unref(pipeline);
        return {};
    }
    struct Hasher {
        GChecksum* cs = nullptr;
        static GstFlowReturn on_new_sample(GstAppSink* app_sink, gpointer data) {
            auto* h = static_cast<Hasher*>(data);
            GstSample* sample = gst_app_sink_pull_sample(app_sink);
            if (!sample) return GST_FLOW_EOS;
            GstBuffer* buffer = gst_sample_get_buffer(sample);
            GstMapInfo map;
            if (buffer && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
                g_checksum_update(h->cs, map.data, map.size);
                gst_buffer_unmap(buffer, &map);
            }
            gst_sample_unref(sample);
            return GST_FLOW_OK;
        }
    };
    Hasher hasher{g_checksum_new(G_CHECKSUM_MD5)};
    // Pull-based: drive the sink from this thread until EOS.
    std::string result;
    GstBus* bus = gst_element_get_bus(pipeline);
    bool done = false;
    bool error_seen = false;
    while (!done && !error_seen) {
        GstMessage* msg = gst_bus_timed_pop_filtered(bus, 200 * GST_MSECOND,
                                                     static_cast<GstMessageType>(
                                                         GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
        if (msg) {
            if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) error_seen = true;
            else done = true;  // EOS
            gst_message_unref(msg);
            break;
        }
        GstSample* sample = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 200 * GST_MSECOND);
        if (sample) {
            GstBuffer* buffer = gst_sample_get_buffer(sample);
            GstMapInfo map;
            if (buffer && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
                g_checksum_update(hasher.cs, map.data, map.size);
                gst_buffer_unmap(buffer, &map);
            }
            gst_sample_unref(sample);
        }
    }
    if (error_seen) {
        // A decode error means we cannot produce a trustworthy MD5: return
        // empty rather than hashing a truncated decode.
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(bus);
        gst_object_unref(sink);
        gst_object_unref(pipeline);
        return {};
    }
    const gchar* digest = g_checksum_get_string(hasher.cs);
    if (digest) result = digest;
    g_checksum_free(hasher.cs);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(bus);
    gst_object_unref(sink);
    gst_object_unref(pipeline);
    return result;
}
bool TrackIdentityMatcher::audio_md5_equal(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty()) return false;
    return lower_str(a) == lower_str(b);
}
bool TrackIdentityMatcher::audio_properties_compatible(const FlacStreamInfo& local,
                                                       const RemoteFileInfo& remote) {
    if (remote.sample_rate > 0 && local.sample_rate > 0 && local.sample_rate != remote.sample_rate)
        return false;
    if (remote.channels > 0 && local.channels > 0 && local.channels != remote.channels)
        return false;
    if (remote.bit_depth > 0 && local.bit_depth > 0 && local.bit_depth != remote.bit_depth)
        return false;
    if (remote.duration_ms > 0 && local.sample_rate > 0 && local.total_samples > 0) {
        double local_ms = static_cast<double>(local.total_samples) * 1000.0 /
                          static_cast<double>(local.sample_rate);
        if (std::fabs(local_ms - static_cast<double>(remote.duration_ms)) > 2000.0)
            return false;
    }
    return true;
}
MatchResult TrackIdentityMatcher::match_local_to_remote(const std::string& local_path,
                                                        const RemoteFileInfo& remote) {
    MatchResult out;
    auto info = read_streaminfo(local_path);
    if (!info) {
        out.reason = "not a FLAC file or unreadable STREAMINFO";
        return out;
    }
    if (!audio_properties_compatible(*info, remote)) {
        out.reason = "audio properties differ";
        return out;
    }
    std::string local_md5 = info->audio_md5;
    std::string method = "flac-streaminfo-md5";
    const bool have_local_md5 = !local_md5.empty();
    const bool have_remote_md5 = !remote.audio_md5.empty();

    if (have_local_md5 && have_remote_md5) {
        if (!audio_md5_equal(local_md5, remote.audio_md5)) {
            out.reason = "audio MD5 differs";
            return out;
        }
        out.matched = true;
        out.method = method;
        out.confidence = 0.99;
        return out;
    }

    // One or both MD5s missing: fall back to decoded-audio MD5 when the local
    // STREAMINFO MD5 is unavailable, then compare if both sides have an MD5.
    if (!have_local_md5) {
        local_md5 = decoded_audio_md5(local_path);
        method = "decoded-audio-md5";
    }
    if (!local_md5.empty() && have_remote_md5) {
        if (!audio_md5_equal(local_md5, remote.audio_md5)) {
            out.reason = "audio MD5 differs";
            return out;
        }
        out.matched = true;
        out.method = method;
        out.confidence = 0.90;
        return out;
    }

    // Neither side offers a usable MD5: rely on the audio-property check
    // already performed above. Lower confidence since audio identity cannot
    // be verified by hash.
    out.matched = true;
    out.method = "audio-properties";
    out.confidence = 0.70;
    return out;
}
}  // namespace lollypop
