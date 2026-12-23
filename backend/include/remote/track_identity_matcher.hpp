#pragma once
#include <optional>
#include <string>
#include "remote/remote_catalogue.hpp"
namespace lollypop {
// [NEW] Local/remote association (spec 6.7). v1 signal is the FLAC
// STREAMINFO audio MD5 plus audio-property validation. Perceptual
// fingerprinting is deferred.
struct FlacStreamInfo {
    std::string audio_md5;  // hex, 32 chars; empty when zero/unavailable
    int sample_rate = 0;
    int bit_depth = 0;
    int channels = 0;
    uint64_t total_samples = 0;
};
struct MatchResult {
    bool matched = false;
    double confidence = 0.0;
    std::string method;
    std::string reason;
};
class TrackIdentityMatcher {
public:
    // Reads the FLAC STREAMINFO block. Nullopt for non-FLAC or unreadable.
    static std::optional<FlacStreamInfo> read_streaminfo(const std::string& path);
    // Decoded-PCM MD5 fallback when STREAMINFO MD5 is zero/unavailable.
    // Deterministic: raw decoded samples, no resampling. Empty on failure.
    static std::string decoded_audio_md5(const std::string& path);
    static MatchResult match_local_to_remote(const std::string& local_path,
                                             const RemoteFileInfo& remote);
    // True when both MD5s are in hand and equal, or when the decoded MD5 matches.
    static bool audio_md5_equal(const std::string& a, const std::string& b);
    static bool audio_properties_compatible(const FlacStreamInfo& local,
                                            const RemoteFileInfo& remote);
};
}  // namespace lollypop
